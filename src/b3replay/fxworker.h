// dlworld fix 2: one persistent worker thread for the effects' builds (sparks, particles), in place of a std::async
// thread created (and joined) per tick inside the render thread's dl_world. Jobs run one at a time in submit order.
#ifndef B3REPLAY_FXWORKER_H
#define B3REPLAY_FXWORKER_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

#include "b3live/core_mask.h"   // the side helper's cores
#include "b3live/clock.h"   // FastClock

#if (defined(__SSE__) || defined(_M_X64)) && !defined(__arm__)
#include <xmmintrin.h>
#endif

#if defined(__vita__)
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#endif

#if defined(__vita__)
extern "C" __attribute__((weak)) void b3vita_thread_label(const char* label);
#endif

namespace b3replay {

class FxWorker {
public:
    FxWorker() {
#if defined(__vita__)
        base_prio_ = sceKernelGetThreadCurrentPriority();
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, std::size_t{512} << 10);
        joinable_ = pthread_create(&th_, &a, [](void* p) -> void* { static_cast<FxWorker*>(p)->run(); return nullptr; }, this) == 0;
        pthread_attr_destroy(&a);
#else
        th_ = std::thread([this] { run(); });
        joinable_ = true;
#endif
    }
    ~FxWorker() {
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
    FxWorker(const FxWorker&) = delete;
    FxWorker& operator=(const FxWorker&) = delete;
    bool ok() const { return joinable_; }

    template <class F>
    std::future<std::invoke_result_t<F>> submit(F&& f) {
        using R = std::invoke_result_t<F>;
        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(f));
        std::future<R> fut = task->get_future();
        if (!joinable_) { (*task)(); return fut; }   // no thread: in place
        {
            std::lock_guard<std::mutex> l(mu_);
            q_.emplace_back([task] { (*task)(); });
        }
        cv_.notify_one();
        return fut;
    }

private:
    void place() {
#if defined(__vita__)
#ifndef SCE_KERNEL_CPU_MASK_USER_3
#define SCE_KERNEL_CPU_MASK_USER_3 0x00080000
#endif
        int core = 2;
        if (const char* e = std::getenv("B3NATIVE_EFFECTS_CORE"); e && *e) core = *e >= '0' && *e <= '3' ? *e - '0' : -1;
        if (core == 3 && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, SCE_KERNEL_CPU_MASK_USER_3) < 0) core = 2;
        if (core >= 0 && core <= 2)
            sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, core == 0 ? SCE_KERNEL_CPU_MASK_USER_0
                                                                         : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1
                                                                                     : SCE_KERNEL_CPU_MASK_USER_2);
        int down = 1;
        if (const char* e = std::getenv("B3NATIVE_EFFECTS_PRIO"); e && *e) down = std::atoi(e);
        int now = base_prio_;
        if (down != 0 && base_prio_ + down >= 64 && base_prio_ + down <= 191 &&
            sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, base_prio_ + down) >= 0)
            now = base_prio_ + down;
        std::printf("[b3live] effects worker: core %d, priority %d (the render thread's %d)\n", core, now, base_prio_);
        std::fflush(stdout);
        if (b3vita_thread_label) b3vita_thread_label("fx");   // r9C: the meter's thread map
#endif
    }
    void run() {
        place();
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [this] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;   // stop with nothing left
                job = std::move(q_.front());
                q_.pop_front();
            }
            job();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool stop_ = false;
    bool joinable_ = false;
    int base_prio_ = 0;
#if defined(__vita__)
    pthread_t th_{};
#else
    std::thread th_;
#endif
};

// one job at a time on a helper thread, taken back by the caller when the helper has not started it (so the caller
// never waits for a job still queued behind other work).
class SideWorker {
public:
    SideWorker(const char* label, const char* core_env, const char* core, const char* prio_env, int down)
        : label_(label), core_env_(core_env), core_(core), prio_env_(prio_env), down_(down) {
#if defined(__vita__)
        base_prio_ = sceKernelGetThreadCurrentPriority();
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, std::size_t{256} << 10);
        joinable_ = pthread_create(&th_, &a, [](void* p) -> void* { static_cast<SideWorker*>(p)->run(); return nullptr; }, this) == 0;
        pthread_attr_destroy(&a);
#else
        th_ = std::thread([this] { run(); });
        joinable_ = true;
#endif
    }
    ~SideWorker() {
        {
            std::lock_guard<std::mutex> l(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (!joinable_) return;
#if defined(__vita__)
        pthread_join(th_, nullptr);
#else
        th_.join();
#endif
    }
    SideWorker(const SideWorker&) = delete;
    SideWorker& operator=(const SideWorker&) = delete;
    bool ok() const { return joinable_; }
    bool pending() const { return st_.load(std::memory_order_acquire) != kIdle; }
    // effects.cpp fx_early_kick, B3NATIVE_FX_EARLY_RETAKE: the kicked job ran to its end (a wait() returns at once)
    bool finished() const { return st_.load(std::memory_order_acquire) == kDone; }

    // the job (one at a time: the last one joined)
    void kick(void (*fn)(void*), void* arg) {
        fn_ = fn;
        arg_ = arg;
        fpc_ = fp_read();
        {
            std::lock_guard<std::mutex> l(mu_);
            st_.store(kQueued, std::memory_order_release);
        }
        cv_.notify_all();
    }
    // the job not started yet: taken back (the caller runs fn itself, under its own float environment); false: started
    // (or done, or nothing kicked): wait() for it
    bool take_back() {
        int q = kQueued;
        return st_.compare_exchange_strong(q, kIdle, std::memory_order_acq_rel);
    }
    // a started job finished (the caller's wait in ns; 0 when it was done already); the worker idle again
    std::uint64_t wait() {
        std::uint64_t ns = 0;
        const int s = st_.load(std::memory_order_acquire);
        if (s == kIdle || s == kQueued) return 0;
        if (s != kDone) {
            const auto t0 = b3live::FastClock::now();
            const bool b = boost();   // RACE-60 F1 (B3NATIVE_SIDE_WAIT_BOOST_AT)
            {
                std::unique_lock<std::mutex> l(mu_);
                done_cv_.wait(l, [this] { return st_.load(std::memory_order_acquire) == kDone; });
            }
            if (b) unboost();
            ns = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b3live::FastClock::now() - t0).count());
        }
        st_.store(kIdle, std::memory_order_release);
        return ns;
    }
    // wait() bounded by `max_ns`: true when the started job is done within it (the worker idle again; `wait_ns` how
    // long the caller waited)
    bool wait_for(std::uint64_t max_ns, std::uint64_t* wait_ns = nullptr) {
        if (wait_ns) *wait_ns = 0;
        const int s = st_.load(std::memory_order_acquire);
        if (s == kIdle || s == kQueued) return false;
        if (s != kDone) {
            const auto t0 = b3live::FastClock::now();
            const bool b = boost();   // RACE-60 F1 (B3NATIVE_SIDE_WAIT_BOOST_AT)
            std::unique_lock<std::mutex> l(mu_);
            const bool done = done_cv_.wait_for(l, std::chrono::nanoseconds(static_cast<long long>(max_ns)),
                                                [this] { return st_.load(std::memory_order_acquire) == kDone; });
            l.unlock();
            if (b) unboost();
            if (wait_ns) *wait_ns = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b3live::FastClock::now() - t0).count());
            if (!done) return false;
        }
        st_.store(kIdle, std::memory_order_release);
        return true;
    }
    // the job done: true when the helper ran it (`wait_ns`: how long the caller waited for it), false when it was taken
    // back and run here (or nothing was kicked)
    bool join(std::uint64_t* wait_ns = nullptr) {
        if (wait_ns) *wait_ns = 0;
        int q = kQueued;
        if (st_.compare_exchange_strong(q, kIdle, std::memory_order_acq_rel)) {   // not started: here
            fn_(arg_);
            return false;
        }
        if (q == kIdle) return false;
        if (st_.load(std::memory_order_acquire) != kDone) {
            const auto t0 = b3live::FastClock::now();
            const bool b = boost();   // RACE-60 F1 (B3NATIVE_SIDE_WAIT_BOOST_AT)
            {
                std::unique_lock<std::mutex> l(mu_);
                done_cv_.wait(l, [this] { return st_.load(std::memory_order_acquire) == kDone; });
            }
            if (b) unboost();
            if (wait_ns) *wait_ns = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b3live::FastClock::now() - t0).count());
        }
        st_.store(kIdle, std::memory_order_release);
        return true;
    }

    // the waits above that raised the helper (B3NATIVE_SIDE_WAIT_BOOST_AT)
    std::uint64_t boosts() const { return boosts_.load(std::memory_order_relaxed); }
    // B3NATIVE_FX_PRIO_CRASH=<step>, default 0 off; Vita only; called by the render thread, Effects::fx_prio_crash,
    // each frame
    static int prio_crash_step() {
        static const int v = [] { const char* e = std::getenv("B3NATIVE_FX_PRIO_CRASH"); return e && *e ? std::atoi(e) : 0; }();
        return v;
    }
    bool crash_prio(bool crashed) {
#if defined(__vita__)
        const int step = prio_crash_step();
        if (!step || crashed == crashed_) return false;
        const int t = thid_.load(std::memory_order_acquire);
        if (t < 0) return false;   // (not placed yet: the next frame tries again)
        int want = crashed ? base_prio_ + step : run_prio_.load(std::memory_order_acquire);
        if (core0_.load(std::memory_order_acquire) && want < 161) want = 161;
        want = want < 64 ? 64 : want > 191 ? 191 : want;
        if (sceKernelChangeThreadPriority(t, want) < 0) return false;
        crashed_ = crashed;
        cur_prio_.store(want, std::memory_order_release);
        prio_changes_.fetch_add(1, std::memory_order_relaxed);
        return true;
#else
        (void)crashed;
        return false;
#endif
    }
    std::uint64_t prio_changes() const { return prio_changes_.load(std::memory_order_relaxed); }
    int prio_now() const { return cur_prio_.load(std::memory_order_relaxed); }
    const char* label() const { return label_; }
    // B3NATIVE_SIDE_WAIT_BOOST_AT=<64..191>, default 0 off; Vita only: while the caller (the render thread, 160) blocks
    // in wait() / wait_for() / join() on a started job
    static int wait_boost_at() {
        static const int v = [] {
            const char* e = std::getenv("B3NATIVE_SIDE_WAIT_BOOST_AT");
            const int p = e && *e ? std::atoi(e) : 0;
            return p >= 64 && p <= 191 ? p : 0;
        }();
        return v;
    }

private:
    enum : int { kIdle = 0, kQueued, kRunning, kDone };
    bool boost() {
#if defined(__vita__)
        const int p = wait_boost_at();
        if (!p) return false;
        const int t = thid_.load(std::memory_order_acquire), r = cur_prio_.load(std::memory_order_acquire);   // (the priority in force)
        if (t < 0 || p >= r) return false;
        if (p < 161 && core0_.load(std::memory_order_acquire)) return false;   // core 0, 161 at the highest
        if (sceKernelChangeThreadPriority(t, p) < 0) return false;
        boosts_.fetch_add(1, std::memory_order_relaxed);
        return true;
#else
        return false;
#endif
    }
    void unboost() {
#if defined(__vita__)
        sceKernelChangeThreadPriority(thid_.load(std::memory_order_acquire), cur_prio_.load(std::memory_order_acquire));
#endif
    }
    static std::uintptr_t fp_read() {
#if defined(__arm__) && defined(__ARM_FP) && (defined(__GNUC__) || defined(__clang__))
        std::uint32_t v;
        __asm__ __volatile__("vmrs %0, fpscr" : "=r"(v) : : "memory");
        return v & ~std::uint32_t{0x9F};   // (the control bits; not the sticky flags)
#elif defined(__SSE__) || defined(_M_X64)
        return _mm_getcsr() & ~0x3Fu;
#else
        return 0;
#endif
    }
    static void fp_write(std::uintptr_t v) {
#if defined(__arm__) && defined(__ARM_FP) && (defined(__GNUC__) || defined(__clang__))
        const std::uint32_t w = std::uint32_t(v);
        __asm__ __volatile__("vmsr fpscr, %0" : : "r"(w) : "memory");
#elif defined(__SSE__) || defined(_M_X64)
        _mm_setcsr(unsigned(v));
#else
        (void)v;
#endif
    }
    void place() {
#if defined(__vita__)
        // B3NATIVE_FXHELP_CORE=<core spec> / B3NATIVE_FXHELP_PRIO_AT=<64..191>: every SideWorker (pfx, sfx, popcorn,
        // fxpre) on these cores / at this priority instead
        const char* fh_core = std::getenv("B3NATIVE_FXHELP_CORE");
        const char* fh_prio = std::getenv("B3NATIVE_FXHELP_PRIO_AT");
        const bool fh_on = (fh_core && *fh_core) || (fh_prio && *fh_prio);
        unsigned mask = b3live::core_spec(fh_core && *fh_core ? fh_core : std::getenv(core_env_), core_).mask;
        if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
            mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
        }
        char ctext[16];
        int down = down_;
        if (const char* e = std::getenv(prio_env_); e && *e) down = std::atoi(e);
        int now = base_prio_;
        if (!fh_on) {
            if (down != 0 && base_prio_ + down >= 64 && base_prio_ + down <= 191 && sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, base_prio_ + down) >= 0)
                now = base_prio_ + down;
        } else {
            int want = base_prio_ + down;
            if (fh_prio && *fh_prio) want = std::atoi(fh_prio);
            const bool on0 = (mask & 0x10000u) != 0;
            if (on0 && want < 161) want = 161;   // (core 0: 161 at the highest)
            if (want != base_prio_ && want >= 64 && want <= 191 && sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, want) >= 0) now = want;
            core0_.store(on0, std::memory_order_release);
            char c2[16];
            std::printf("[b3live] RACE-LIMIT T0 item 4 %s helper (B3NATIVE_FXHELP_CORE %s, B3NATIVE_FXHELP_PRIO_AT %s): core %s, priority %d%s\n",
                        label_, fh_core && *fh_core ? fh_core : "unset", fh_prio && *fh_prio ? fh_prio : "unset", b3live::core_text(mask, c2),
                        sceKernelGetThreadCurrentPriority(), on0 ? " (core 0 in the mask: 161 at the highest, no wait boost above it)" : "");
        }
        std::printf("[b3live] %s helper (WP-K): core %s, priority %d (the render thread's %d)\n", label_, b3live::core_text(mask, ctext),
                    now, base_prio_);
        run_prio_.store(sceKernelGetThreadCurrentPriority(), std::memory_order_release);
        cur_prio_.store(run_prio_.load(std::memory_order_relaxed), std::memory_order_release);   // CRASH60 WP-D
        thid_.store(sceKernelGetThreadId(), std::memory_order_release);
        if (wait_boost_at())
            std::printf("[b3live] %s helper: RACE-60 F1 wait boost (B3NATIVE_SIDE_WAIT_BOOST_AT %d): at that priority while the render thread "
                        "waits on it, %d otherwise\n", label_, wait_boost_at(), run_prio_.load());
        std::fflush(stdout);
        if (b3vita_thread_label) b3vita_thread_label(label_);
#endif
    }
    void run() {
        place();
        for (;;) {
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [this] { return stop_ || st_.load(std::memory_order_acquire) == kQueued; });
                if (stop_) return;
            }
            int q = kQueued;
            if (!st_.compare_exchange_strong(q, kRunning, std::memory_order_acq_rel)) continue;   // taken back
            const std::uintptr_t own = fp_read();
            fp_write(fpc_);
            fn_(arg_);
            fp_write(own);
            {
                std::lock_guard<std::mutex> l(mu_);
                st_.store(kDone, std::memory_order_release);
            }
            done_cv_.notify_all();
        }
    }
    const char* label_;
    const char* core_env_;
    const char* core_;   // the default core spec (several digits allowed)
    const char* prio_env_;
    int down_;
    std::mutex mu_;
    std::condition_variable cv_, done_cv_;
    std::atomic<int> st_{kIdle};
    void (*fn_)(void*) = nullptr;
    void* arg_ = nullptr;
    std::uintptr_t fpc_ = 0;
    bool stop_ = false;
    bool joinable_ = false;
    int base_prio_ = 0;
    std::atomic<int> thid_{-1}, run_prio_{0};   // the helper's thread id and own priority (set in place())
    std::atomic<std::uint64_t> boosts_{0};
    std::atomic<bool> core0_{false};   // placed by B3NATIVE_FXHELP_* with core 0 in its mask
    std::atomic<int> cur_prio_{0};             // the priority in force (run_prio_, or the crash one)
    std::atomic<std::uint64_t> prio_changes_{0};
    bool crashed_ = false;                     // (the render thread's: crash_prio)
#if defined(__vita__)
    pthread_t th_{};
#else
    std::thread th_;
#endif
};

}  // namespace b3replay

#endif
