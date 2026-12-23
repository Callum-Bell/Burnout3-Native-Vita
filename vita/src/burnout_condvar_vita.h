// The Vita's condition variable (docs/VITA.md, "The condition variable"; the algorithm: burnout_condvar.h). Vita-only
// (PLATFORM_VITA). The link wraps VitaSDK's six pthread_cond_* functions (cmake/BurnoutVitaCondvar.cmake:
// -Wl,--wrap=pthread_cond_init and the others), so every call the game, the runtime and libstdc++ make
// (std::condition_variable, condition_variable_any, the static-local guards) reaches the __wrap_ functions below. The
// SDK's own functions stay reachable as __real_ (tests/vita/condvar_check.cpp runs both).
//
// A pthread_cond_t of VitaSDK's pthread library is a pointer: PTHREAD_COND_INITIALIZER (-1) until the first use, then
// the object behind it. Here the object is ours, made at the first wait or by pthread_cond_init. The SDK's own
// functions never see one of ours, and ours never take one of the SDK's (they end the process if one reaches them).
// The SDK's mutex stays: the caller's pthread_mutex_t is released and taken with pthread_mutex_unlock and _lock.
#pragma once

#include <pthread.h>

#include <cstdint>

extern "C" {
int __wrap_pthread_cond_init(pthread_cond_t* cond, const pthread_condattr_t* attr);
int __wrap_pthread_cond_destroy(pthread_cond_t* cond);
int __wrap_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex);
int __wrap_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* abstime);
int __wrap_pthread_cond_signal(pthread_cond_t* cond);
int __wrap_pthread_cond_broadcast(pthread_cond_t* cond);

// VitaSDK's own (pthread-embedded's), for the device check's "sdk" mode only. Make their condition variables with
// __real_pthread_cond_init: the SDK's wait makes a PTHREAD_COND_INITIALIZER one by calling pthread_cond_init, which
// the link sends to ours.
int __real_pthread_cond_init(pthread_cond_t* cond, const pthread_condattr_t* attr);
int __real_pthread_cond_destroy(pthread_cond_t* cond);
int __real_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex);
int __real_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* abstime);
int __real_pthread_cond_signal(pthread_cond_t* cond);
int __real_pthread_cond_broadcast(pthread_cond_t* cond);
}

namespace burnout_condvar_vita {

struct Stats {
    uint32_t made = 0;         // condition variables made so far
    uint32_t live = 0;         // made and not destroyed
    uint32_t threadSemas = 0;  // threads' semaphores alive (one per thread that has waited)
};
Stats stats();

}  // namespace burnout_condvar_vita
