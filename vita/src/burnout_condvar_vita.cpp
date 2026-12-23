// The Vita's condition variable: burnout_condvar.h's algorithm on the Vita kernel's semaphores, behind VitaSDK's
// pthread_cond_* names (burnout_condvar_vita.h, docs/VITA.md "The condition variable"). Vita-only (PLATFORM_VITA).
//
// - Each thread's semaphore: sceKernelCreateSema (count 0, max 1, FIFO), made at the thread's first wait and kept in
//   a pthread key whose destructor deletes it when a pthread ends. A wait sleeps in sceKernelWaitSema with no
//   timeout (no polling); a timed wait with the time left, at most 1 s at a time.
// - The internal lock: a kernel lightweight mutex (sceKernelCreateLwMutex), as newlib's heap lock.
// - The clock of an absolute time: gettimeofday for CLOCK_REALTIME (the default), as libstdc++'s system_clock, from
//   which std::condition_variable's timed waits make theirs (VitaSDK's libstdc++ has no pthread_cond_clockwait, and
//   its steady_clock is system_clock); clock_gettime for a CLOCK_MONOTONIC condition attribute.
// - A system call that fails, which the protocol never expects (a semaphore post beyond its count of 1, a wait that
//   is neither posted nor timed out), prints the call and its code to stderr and stops the process with an undefined
//   instruction, so the kernel writes a core dump: never a wakeup or a return made up from a failure.
// Nothing here may use a function-local static with a guard: libstdc++'s guards wait on a condition variable.
#include "burnout_condvar_vita.h"
#include "burnout_condvar.h"

#include <psp2/kernel/error.h>
#include <psp2/kernel/threadmgr.h>

#include <pthread.h>
#include <sys/time.h>
#include <time.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <new>

namespace {

[[noreturn]] void fatal(const char* what, int code) {
    std::fprintf(stderr, "[condvar] %s failed: 0x%08X\n", what, static_cast<unsigned>(code));
    std::fflush(stderr);
    __builtin_trap();
}

std::atomic<uint32_t> g_made{0};
std::atomic<uint32_t> g_live{0};
std::atomic<uint32_t> g_threadSemas{0};

// The key that holds each thread's semaphore: made once, by the first thread that waits.
std::atomic<int> g_keyState{0};  // 0: not made, 1: being made, 2: made
pthread_key_t g_key;

void deleteThreadSema(void* value) {
    const SceUID id = static_cast<SceUID>(reinterpret_cast<uintptr_t>(value));
    if (id <= 0) return;
    const int result = sceKernelDeleteSema(id);
    if (result < 0) fatal("sceKernelDeleteSema (a thread's end)", result);
    g_threadSemas.fetch_sub(1, std::memory_order_relaxed);
}

pthread_key_t threadKey() {
    if (g_keyState.load(std::memory_order_acquire) == 2) return g_key;
    int expected = 0;
    if (g_keyState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        const int error = pthread_key_create(&g_key, deleteThreadSema);
        if (error) fatal("pthread_key_create", error);
        g_keyState.store(2, std::memory_order_release);
        return g_key;
    }
    while (g_keyState.load(std::memory_order_acquire) != 2) sceKernelDelayThread(100);
    return g_key;
}

struct VitaPlatform {
    using Sema = SceUID;
    static constexpr uint32_t kMaxSliceUs = 1000000;

    static Sema threadSema() {
        const pthread_key_t key = threadKey();
        if (void* const value = pthread_getspecific(key)) return static_cast<SceUID>(reinterpret_cast<uintptr_t>(value));
        const SceUID id = sceKernelCreateSema("b3_condvar", SCE_KERNEL_ATTR_THREAD_FIFO, 0, 1, nullptr);
        if (id <= 0) fatal("sceKernelCreateSema", id);
        if (const int error = pthread_setspecific(key, reinterpret_cast<void*>(static_cast<uintptr_t>(id))))
            fatal("pthread_setspecific", error);
        g_threadSemas.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    static void semaWait(Sema sema) {
        const int result = sceKernelWaitSema(sema, 1, nullptr);
        if (result < 0) fatal("sceKernelWaitSema", result);
    }

    static bool semaWaitFor(Sema sema, uint32_t us) {
        SceUInt timeout = us;
        const int result = sceKernelWaitSema(sema, 1, &timeout);
        if (result >= 0) return true;
        if (result == static_cast<int>(SCE_KERNEL_ERROR_WAIT_TIMEOUT)) return false;
        fatal("sceKernelWaitSema (timed)", result);
    }

    static void semaPost(Sema sema) {
        const int result = sceKernelSignalSema(sema, 1);
        if (result < 0) fatal("sceKernelSignalSema", result);
    }

    static void pause() { sceKernelDelayThread(100); }
    static void lateSignalConsumed() {}

    class Lock {
    public:
        bool create() { return sceKernelCreateLwMutex(&m_work, "b3_condvar", 0, 0, nullptr) >= 0; }
        void destroy() {
            const int result = sceKernelDeleteLwMutex(&m_work);
            if (result < 0) fatal("sceKernelDeleteLwMutex", result);
        }
        void lock() {
            const int result = sceKernelLockLwMutex(&m_work, 1, nullptr);
            if (result < 0) fatal("sceKernelLockLwMutex", result);
        }
        void unlock() {
            const int result = sceKernelUnlockLwMutex(&m_work, 1);
            if (result < 0) fatal("sceKernelUnlockLwMutex", result);
        }

    private:
        SceKernelLwMutexWork m_work{};
    };
};

constexpr uint32_t kMagic = 0x56433342u;  // "B3CV"

struct Object {
    uint32_t magic = kMagic;
    clockid_t clock = CLOCK_REALTIME;
    burnout_condvar::CondVar<VitaPlatform> core;
};

// PTHREAD_COND_INITIALIZER is a cast of -1, not a constant expression: never a namespace-scope constant, whose
// dynamic initialisation could come after another file's first wait.
inline pthread_cond_t autoInit() { return PTHREAD_COND_INITIALIZER; }

Object* make(clockid_t clock, int& error) {
    Object* const object = new (std::nothrow) Object;
    if (!object) {
        error = ENOMEM;
        return nullptr;
    }
    object->clock = clock;
    if (!object->core.create()) {
        delete object;
        error = EAGAIN;
        return nullptr;
    }
    g_made.fetch_add(1, std::memory_order_relaxed);
    g_live.fetch_add(1, std::memory_order_relaxed);
    return object;
}

void unmake(Object* object) {
    object->magic = 0;
    delete object;
    g_live.fetch_sub(1, std::memory_order_relaxed);
}

Object* checked(pthread_cond_t value) {
    Object* const object = reinterpret_cast<Object*>(value);
    if (object->magic != kMagic) fatal("a condition variable that b3_condvar did not make (magic)", object->magic);
    return object;
}

// The object behind *cond; a PTHREAD_COND_INITIALIZER one is made here (the first thread to store wins). nullptr with
// `error` set when there is none: EINVAL for a destroyed or never initialised one; with makeIfAuto false, nullptr and
// error 0 for one still PTHREAD_COND_INITIALIZER.
Object* objectOf(pthread_cond_t* cond, bool makeIfAuto, int& error) {
    error = 0;
    if (!cond) {
        error = EINVAL;
        return nullptr;
    }
    pthread_cond_t value = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    if (value == autoInit()) {
        if (!makeIfAuto) return nullptr;
        Object* const made = make(CLOCK_REALTIME, error);
        if (!made) return nullptr;
        pthread_cond_t expected = autoInit();
        if (__atomic_compare_exchange_n(cond, &expected, reinterpret_cast<pthread_cond_t>(made), false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return made;
        made->core.destroy();
        unmake(made);
        value = expected;
    }
    if (!value) {
        error = EINVAL;
        return nullptr;
    }
    return checked(value);
}

int64_t nowUs(clockid_t clock) {
    if (clock == CLOCK_REALTIME) {
        timeval now{};
        gettimeofday(&now, nullptr);
        return static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_usec;
    }
    timespec now{};
    clock_gettime(clock, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
}

}  // namespace

extern "C" int __wrap_pthread_cond_init(pthread_cond_t* cond, const pthread_condattr_t* attr) {
    if (!cond) return EINVAL;
    clockid_t clock = CLOCK_REALTIME;
    if (attr) {
        // The SDK's pthread_condattr_init leaves the clock 0 (its calloc); pthread_condattr_setclock takes
        // CLOCK_REALTIME (1) and CLOCK_MONOTONIC (4) only.
        clockid_t asked = 0;
        if (pthread_condattr_getclock(attr, &asked) != 0) return EINVAL;
        if (asked == CLOCK_MONOTONIC)
            clock = CLOCK_MONOTONIC;
        else if (asked != 0 && asked != CLOCK_REALTIME)
            return EINVAL;
    }
    int error = 0;
    Object* const object = make(clock, error);
    if (!object) return error;
    __atomic_store_n(cond, reinterpret_cast<pthread_cond_t>(object), __ATOMIC_RELEASE);
    return 0;
}

extern "C" int __wrap_pthread_cond_destroy(pthread_cond_t* cond) {
    if (!cond) return EINVAL;
    pthread_cond_t value = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    if (value == autoInit()) {
        // Never used, so nothing was made.
        if (__atomic_compare_exchange_n(cond, &value, static_cast<pthread_cond_t>(nullptr), false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return 0;
    }
    if (!value) return EINVAL;
    Object* const object = checked(value);
    if (const int error = object->core.destroy()) return error;
    __atomic_store_n(cond, static_cast<pthread_cond_t>(nullptr), __ATOMIC_RELEASE);
    unmake(object);
    return 0;
}

extern "C" int __wrap_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
    int error = 0;
    Object* const object = objectOf(cond, true, error);
    if (!object) return error;
    return object->core.wait([mutex] { return pthread_mutex_unlock(mutex); },
                             [mutex] { return pthread_mutex_lock(mutex); });
}

extern "C" int __wrap_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                             const struct timespec* abstime) {
    if (!abstime || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000) return EINVAL;
    int error = 0;
    Object* const object = objectOf(cond, true, error);
    if (!object) return error;
    // In microseconds, rounded up (never early); seconds capped where the product would overflow (31,000 years).
    constexpr int64_t kMaxSeconds = 1000000000000LL;
    int64_t seconds = static_cast<int64_t>(abstime->tv_sec);
    if (seconds > kMaxSeconds) seconds = kMaxSeconds;
    const int64_t deadline = seconds * 1000000 + (static_cast<int64_t>(abstime->tv_nsec) + 999) / 1000;
    const clockid_t clock = object->clock;
    return object->core.waitTimed([mutex] { return pthread_mutex_unlock(mutex); },
                                  [mutex] { return pthread_mutex_lock(mutex); },
                                  [deadline, clock] { return deadline - nowUs(clock); });
}

extern "C" int __wrap_pthread_cond_signal(pthread_cond_t* cond) {
    int error = 0;
    Object* const object = objectOf(cond, false, error);
    // Still PTHREAD_COND_INITIALIZER: nobody has waited on it, so there is nobody to wake.
    if (!object) return error;
    object->core.signal();
    return 0;
}

extern "C" int __wrap_pthread_cond_broadcast(pthread_cond_t* cond) {
    int error = 0;
    Object* const object = objectOf(cond, false, error);
    if (!object) return error;
    object->core.broadcast();
    return 0;
}

namespace burnout_condvar_vita {

Stats stats() {
    Stats stats;
    stats.made = g_made.load(std::memory_order_relaxed);
    stats.live = g_live.load(std::memory_order_relaxed);
    stats.threadSemas = g_threadSemas.load(std::memory_order_relaxed);
    return stats;
}

}  // namespace burnout_condvar_vita
