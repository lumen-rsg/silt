#pragma once

#include <errno.h>
#include <sys/types.h>

#ifndef PTHREAD_MUTEX_INITIALIZER
#define PTHREAD_MUTEX_INITIALIZER ((pthread_mutex_t)0)
#endif
#ifndef PTHREAD_ONCE_INIT
#define PTHREAD_ONCE_INIT _PTHREAD_ONCE_INIT
#endif
#ifndef PTHREAD_RWLOCK_INITIALIZER
#define PTHREAD_RWLOCK_INITIALIZER ((pthread_rwlock_t)0)
#endif

static inline int pthread_once(pthread_once_t* once, void (*cb)(void)) {
    if (!once->init_executed) {
        once->init_executed = 1;
        cb();
    }
    return 0;
}

static inline pthread_t pthread_self(void) {
    return (pthread_t)1;
}

static inline int pthread_equal(pthread_t a, pthread_t b) {
    return a == b;
}

static inline int pthread_mutex_init(pthread_mutex_t* m,
                                     const pthread_mutexattr_t* a) {
    (void)a;
    if (m) *m = 0;
    return 0;
}

static inline int pthread_mutex_destroy(pthread_mutex_t* m) {
    (void)m;
    return 0;
}

static inline int pthread_mutex_lock(pthread_mutex_t* m) {
    (void)m;
    return 0;
}

static inline int pthread_mutex_unlock(pthread_mutex_t* m) {
    (void)m;
    return 0;
}
