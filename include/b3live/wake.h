// wake.h -- the hot handoffs' polling sleeps replaced by waits woken at the producer.
// B3NATIVE_EVENT_WAKE (default 1; 0: the sleeps): the feed decoder's 1 ms naps (livefeed.cpp), the game thread's lag bound
// and scene waits (inproc.cpp b3r_lag_wait, b3r_scene_wait) and the render loop's "nothing new yet" passes (live.cpp) wait
// on an Event instead, each with a timeout as the fallback:
//   records  the in-process feed got a record or was closed (b3live/inproc.h push / close)
//   room     the render thread took the feed decoder's ticks (LiveFeed::drain_worker)
//   ticks    the feed decoder queued a tick (LiveFeed::worker_run)
//   pass     the render loop finished a pass (live.cpp, after publish_picture)
// Wall time only: what each wait waits for, and everything the game computes, are unchanged.
// Event: a generation counter. A waiter takes ticket() BEFORE it looks at the state, then wait(ticket): a notify() after the
// ticket returns at once. notify() is an atomic increment plus a load while nobody waits; with a waiter it locks / unlocks
// the mutex and notifies. (Dekker on seq_cst: the notifier's increment then waiters load, the waiter's waiters increment then
// generation load: at least one sees the other.)
#ifndef B3LIVE_WAKE_H
#define B3LIVE_WAKE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace b3live {

inline bool event_wake_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_EVENT_WAKE"); return !(e && *e == '0'); }();
    return on;
}

struct Event {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<std::uint32_t> gen{0};
    std::atomic<int> waiters{0};
    std::atomic<std::uint64_t> notifies{0}, waits{0}, woken{0}, timeouts{0};

    std::uint32_t ticket() const { return gen.load(std::memory_order_seq_cst); }
    void notify() {
        gen.fetch_add(1, std::memory_order_seq_cst);
        notifies.fetch_add(1, std::memory_order_relaxed);
        if (waiters.load(std::memory_order_seq_cst) > 0) {
            { std::lock_guard<std::mutex> l(mu); }
            cv.notify_all();
        }
    }
    // until a notify() after `seen` or `timeout_us`; true: woken (or one had come already)
    bool wait(std::uint32_t seen, std::uint32_t timeout_us) {
        waits.fetch_add(1, std::memory_order_relaxed);
        if (gen.load(std::memory_order_seq_cst) != seen) { woken.fetch_add(1, std::memory_order_relaxed); return true; }
        waiters.fetch_add(1, std::memory_order_seq_cst);
        bool ok;
        {
            std::unique_lock<std::mutex> l(mu);
            ok = cv.wait_for(l, std::chrono::microseconds(timeout_us), [&] { return gen.load(std::memory_order_seq_cst) != seen; });
        }
        waiters.fetch_sub(1, std::memory_order_seq_cst);
        (ok ? woken : timeouts).fetch_add(1, std::memory_order_relaxed);
        return ok;
    }
};

struct Wakes {
    Event records, room, ticks, pass;
};
inline Wakes& wakes() {
    static Wakes w;
    return w;
}

// "[b3live] FE-9 event wake (B3NATIVE_EVENT_WAKE n): records W waits (T timed out) / N signals, room ..., ticks ...,
// pass ..." into out (at most n bytes)
inline void wake_line(char* out, std::size_t n) {
    Wakes& w = wakes();
    const auto part = [](const Event& e, char* p, std::size_t m, const char* name) {
        return std::snprintf(p, m, " %s %llu waits (%llu timed out) / %llu signals,", name,
                             static_cast<unsigned long long>(e.waits.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(e.timeouts.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(e.notifies.load(std::memory_order_relaxed)));
    };
    int k = std::snprintf(out, n, "[b3live] FE-9 event wake (B3NATIVE_EVENT_WAKE %d):", event_wake_on() ? 1 : 0);
    const Event* ev[4] = {&w.records, &w.room, &w.ticks, &w.pass};
    const char* names[4] = {"records", "room", "ticks", "pass"};
    for (int i = 0; i < 4 && k > 0 && std::size_t(k) < n; ++i) k += part(*ev[i], out + k, n - std::size_t(k), names[i]);
    if (k > 0 && std::size_t(k) <= n && out[k - 1] == ',') out[k - 1] = 0;
}

}  // namespace b3live

#endif
