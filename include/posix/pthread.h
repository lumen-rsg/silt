#pragma once

#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#if !defined(_POSIX_THREADS)
typedef unsigned long pthread_rwlock_t;
typedef unsigned long pthread_rwlockattr_t;
#endif

#ifndef PTHREAD_MUTEX_INITIALIZER
#define PTHREAD_MUTEX_INITIALIZER ((pthread_mutex_t)0)
#endif
#ifndef PTHREAD_ONCE_INIT
#define PTHREAD_ONCE_INIT _PTHREAD_ONCE_INIT
#endif
#ifndef PTHREAD_RWLOCK_INITIALIZER
#define PTHREAD_RWLOCK_INITIALIZER ((pthread_rwlock_t)0)
#endif
#ifndef PTHREAD_COND_INITIALIZER
#define PTHREAD_COND_INITIALIZER ((pthread_cond_t)0)
#endif

#ifndef PTHREAD_MUTEX_NORMAL
#define PTHREAD_MUTEX_NORMAL     0
#endif
#ifndef PTHREAD_MUTEX_RECURSIVE
#define PTHREAD_MUTEX_RECURSIVE  1
#endif
#ifndef PTHREAD_MUTEX_ERRORCHECK
#define PTHREAD_MUTEX_ERRORCHECK 2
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

static inline int pthread_mutexattr_init(pthread_mutexattr_t* attr) {
    if (attr) *attr = (pthread_mutexattr_t){ 0 };
    return 0;
}

static inline int pthread_mutexattr_destroy(pthread_mutexattr_t* attr) {
    (void)attr;
    return 0;
}

static inline int pthread_mutexattr_settype(pthread_mutexattr_t* attr,
                                            int type) {
    (void)attr;
    (void)type;
    return 0;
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

static inline int pthread_mutex_trylock(pthread_mutex_t* m) {
    (void)m;
    return 0;
}

static inline int pthread_mutex_unlock(pthread_mutex_t* m) {
    (void)m;
    return 0;
}

static inline int pthread_cond_init(pthread_cond_t* c,
                                    const pthread_condattr_t* a) {
    (void)a;
    if (c) *c = 0;
    return 0;
}

static inline int pthread_cond_destroy(pthread_cond_t* c) {
    (void)c;
    return 0;
}

static inline int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    (void)c;
    (void)m;
    return 0;
}

static inline int pthread_cond_timedwait(pthread_cond_t* c,
                                         pthread_mutex_t* m,
                                         const struct timespec* abstime) {
    (void)c;
    (void)m;
    (void)abstime;
    return ETIMEDOUT;
}

static inline int pthread_cond_signal(pthread_cond_t* c) {
    (void)c;
    return 0;
}

static inline int pthread_cond_broadcast(pthread_cond_t* c) {
    (void)c;
    return 0;
}

static inline int pthread_rwlock_init(pthread_rwlock_t* rw,
                                      const pthread_rwlockattr_t* a) {
    (void)a;
    if (rw) *rw = 0;
    return 0;
}

static inline int pthread_rwlock_destroy(pthread_rwlock_t* rw) {
    (void)rw;
    return 0;
}

static inline int pthread_rwlock_rdlock(pthread_rwlock_t* rw) {
    (void)rw;
    return 0;
}

static inline int pthread_rwlock_wrlock(pthread_rwlock_t* rw) {
    (void)rw;
    return 0;
}

static inline int pthread_rwlock_unlock(pthread_rwlock_t* rw) {
    (void)rw;
    return 0;
}

#define _SILT_PTHREAD_KEY_MAX 16U

static inline void** _silt_pthread_key_slots(void) {
    static void* slots[_SILT_PTHREAD_KEY_MAX];
    return slots;
}

static inline unsigned int* _silt_pthread_key_next(void) {
    static unsigned int next = 1U;
    return &next;
}

static inline int pthread_key_create(pthread_key_t* key,
                                     void (*destructor)(void*)) {
    (void)destructor;
    if (!key) return EINVAL;
    unsigned int* next = _silt_pthread_key_next();
    if (*next >= _SILT_PTHREAD_KEY_MAX) return EAGAIN;
    *key = (pthread_key_t)(*next)++;
    _silt_pthread_key_slots()[*key] = (void*)0;
    return 0;
}

static inline int pthread_key_delete(pthread_key_t key) {
    if ((unsigned int)key < _SILT_PTHREAD_KEY_MAX) {
        _silt_pthread_key_slots()[key] = (void*)0;
    }
    return 0;
}

static inline void* pthread_getspecific(pthread_key_t key) {
    if ((unsigned int)key >= _SILT_PTHREAD_KEY_MAX) return (void*)0;
    return _silt_pthread_key_slots()[key];
}

static inline int pthread_setspecific(pthread_key_t key, const void* value) {
    if ((unsigned int)key >= _SILT_PTHREAD_KEY_MAX) return EINVAL;
    _silt_pthread_key_slots()[key] = (void*)(uintptr_t)value;
    return 0;
}
