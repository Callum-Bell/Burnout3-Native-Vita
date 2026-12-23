// A condition variable that cannot lose a wakeup (docs/VITA.md, "The condition variable"). The Vita build puts it
// under every std::condition_variable (src/vita/burnout_condvar_vita.cpp wraps pthread_cond_* at link time); this
// header is the algorithm alone, with no Vita call, so the PC's ps2x_tests run it too (ps2xTest/src/
// vita_condvar_tests.cpp, with a host semaphore).
//
// Each waiting thread sleeps on a semaphore of its own (count 0 or 1, made once per thread by the platform). The
// condition variable keeps its waiters in a FIFO list under a small internal lock:
// - wait: put itself at the end of the list while it still holds the caller's mutex, release the mutex, sleep on its
//   own semaphore, take the mutex again. A thread that changes the state under the mutex after that release finds
//   the waiter in the list, so its signal reaches the waiter's semaphore, which keeps the post even when the waiter
//   has not started to sleep yet;
// - signal: take the first waiter off the list and post its semaphore; broadcast: every waiter;
// - timed wait: when the time is up, the waiter takes itself off the list. If a signal already took it off, the
//   signal's post is coming or there: the waiter consumes it before returning (and returns 0, as the signal is
//   used), so no post is ever left for its next wait.
// No waiter wakes without a signal, and every signal sent to a waiter in the list wakes it.
//
// The platform P provides:
//   using Sema = ...;                           // a handle of one thread's semaphore (copied freely)
//   static Sema threadSema();                   // the calling thread's own semaphore, made at its first wait
//   static void semaWait(Sema);                 // until posted
//   static bool semaWaitFor(Sema, uint32_t us); // true when posted, false when the time ran out
//   static void semaPost(Sema);
//   static void pause();                        // a short sleep (destroy waits for woken waiters still leaving)
//   static void lateSignalConsumed();           // a timed wait used a signal that came as its time ran out (counted
//                                               // by the tests; nothing on the Vita)
//   static constexpr uint32_t kMaxSliceUs;      // the longest single timed sleep; longer waits sleep again
//   class Lock { bool create(); void destroy(); void lock(); void unlock(); };  // the internal lock
// The semaphore calls and the lock end the process when the system call fails (a broken protocol, such as a second
// post to a semaphore of count 1, is one of those failures): nothing here returns a failure as a wakeup.
#pragma once

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>

namespace burnout_condvar {

template <class P>
class CondVar {
public:
    using Sema = typename P::Sema;

    // On memory its owner allocated, before any other call. False when the internal lock cannot be made.
    bool create() {
        m_head = nullptr;
        m_tail = nullptr;
        m_queued = 0;
        m_inside.store(0, std::memory_order_relaxed);
        return m_lock.create();
    }

    // 0, or EBUSY while a thread waits in the list (POSIX). Waiters a signal has woken may still be leaving their
    // wait (they last touch this object when they leave): destroy waits for them, so a condition variable may be
    // destroyed as soon as no thread is blocked on it, broadcast just before included.
    int destroy() {
        m_lock.lock();
        const bool busy = m_head != nullptr;
        m_lock.unlock();
        if (busy) return EBUSY;
        while (m_inside.load(std::memory_order_acquire) != 0) P::pause();
        m_lock.destroy();
        return 0;
    }

    // unlockUser() and relockUser() release and take the caller's mutex and return 0 or an error code. Returns 0, or
    // the mutex's error.
    template <class Unlock, class Relock>
    int wait(Unlock&& unlockUser, Relock&& relockUser) {
        Waiter self;
        self.sema = P::threadSema();
        enqueue(self);
        if (const int error = unlockUser()) {
            withdraw(self);
            leave();
            return error;
        }
        P::semaWait(self.sema);
        leave();
        return relockUser();
    }

    // As wait, until remainingUs() (microseconds to the deadline, read again after each sleep) is 0 or less.
    // Returns 0 when signalled, ETIMEDOUT when the time ran out (without releasing the mutex when it already had),
    // or the mutex's error.
    template <class Unlock, class Relock, class Remaining>
    int waitTimed(Unlock&& unlockUser, Relock&& relockUser, Remaining&& remainingUs) {
        if (remainingUs() <= 0) return ETIMEDOUT;
        Waiter self;
        self.sema = P::threadSema();
        enqueue(self);
        if (const int error = unlockUser()) {
            withdraw(self);
            leave();
            return error;
        }
        bool timedOut = false;
        for (;;) {
            const int64_t left = remainingUs();
            if (left <= 0) {
                timedOut = withdraw(self);
                break;
            }
            const uint32_t slice = left > static_cast<int64_t>(P::kMaxSliceUs) ? P::kMaxSliceUs
                                                                                : static_cast<uint32_t>(left);
            if (P::semaWaitFor(self.sema, slice)) break;
        }
        leave();
        if (const int error = relockUser()) return error;
        return timedOut ? ETIMEDOUT : 0;
    }

    // Wakes the longest waiter, if any.
    void signal() {
        m_lock.lock();
        Waiter* const waiter = m_head;
        Sema sema{};
        if (waiter) {
            m_head = waiter->next;
            if (!m_head) m_tail = nullptr;
            --m_queued;
            waiter->queued = false;
            sema = waiter->sema;
        }
        m_lock.unlock();
        // The waiter cannot leave its wait before this post, so its semaphore lives; its list entry (on its stack)
        // is not read after the unlock.
        if (waiter) P::semaPost(sema);
    }

    // Wakes every waiter in the list.
    void broadcast() {
        m_lock.lock();
        Waiter* waiter = m_head;
        m_head = nullptr;
        m_tail = nullptr;
        m_queued = 0;
        for (Waiter* w = waiter; w; w = w->next) w->queued = false;
        m_lock.unlock();
        while (waiter) {
            // Read before the post: once posted, the waiter may return and its entry is gone. The entries after it
            // stay until their own post.
            Waiter* const next = waiter->next;
            const Sema sema = waiter->sema;
            P::semaPost(sema);
            waiter = next;
        }
    }

    // The threads in the list now (the tests use it to order their waiters).
    size_t queued() {
        m_lock.lock();
        const size_t count = m_queued;
        m_lock.unlock();
        return count;
    }

private:
    struct Waiter {
        Waiter* next = nullptr;
        Sema sema{};
        bool queued = false;  // in the list; changed only under m_lock
    };

    void enqueue(Waiter& self) {
        m_lock.lock();
        self.next = nullptr;
        self.queued = true;
        if (m_tail)
            m_tail->next = &self;
        else
            m_head = &self;
        m_tail = &self;
        ++m_queued;
        m_inside.fetch_add(1, std::memory_order_relaxed);
        m_lock.unlock();
    }

    // True when the waiter took itself off the list (no signal reached it). False when a signal had already taken it
    // off: its post is then consumed here.
    bool withdraw(Waiter& self) {
        m_lock.lock();
        const bool mine = self.queued;
        if (mine) {
            Waiter* previous = nullptr;
            Waiter* w = m_head;
            while (w && w != &self) {
                previous = w;
                w = w->next;
            }
            if (w) {
                if (previous)
                    previous->next = self.next;
                else
                    m_head = self.next;
                if (m_tail == &self) m_tail = previous;
                --m_queued;
            }
            self.queued = false;
        }
        m_lock.unlock();
        if (!mine) {
            P::semaWait(self.sema);
            P::lateSignalConsumed();
        }
        return mine;
    }

    // The waiter's last touch of this object.
    void leave() { m_inside.fetch_sub(1, std::memory_order_release); }

    typename P::Lock m_lock;
    Waiter* m_head = nullptr;
    Waiter* m_tail = nullptr;
    size_t m_queued = 0;
    // Waiters between their entry into the list and their last touch of this object.
    std::atomic<uint32_t> m_inside{0};
};

}  // namespace burnout_condvar
