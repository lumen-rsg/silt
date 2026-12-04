#pragma once

#include <errno.h>
#include <signal.h>
#include <sys/types.h>

#define PTHREAD_MUTEX_INITIALIZER ((pthread_mutex_t)0)
#define PTHREAD_COND_INITIALIZER ((pthread_cond_t)0)

static inline int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
    (void)m; (void)a; return 0;
}
static inline int pthread_mutex_destroy(pthread_mutex_t* m) { (void)m; return 0; }
static inline int pthread_mutex_lock(pthread_mutex_t* m) { (void)m; return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t* m) { (void)m; return 0; }

static inline int pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) {
    (void)c; (void)a; return 0;
}
static inline int pthread_cond_destroy(pthread_cond_t* c) { (void)c; return 0; }
static inline int pthread_cond_signal(pthread_cond_t* c) { (void)c; return 0; }
static inline int pthread_cond_broadcast(pthread_cond_t* c) { (void)c; return 0; }
static inline int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    (void)c; (void)m; return 0;
}

static inline int pthread_create(pthread_t* t, const pthread_attr_t* a,
                                 void* (*fn)(void*), void* arg) {
    (void)t; (void)a; (void)fn; (void)arg;
    return EAGAIN;
}
static inline int pthread_join(pthread_t t, void** ret) {
    (void)t; if (ret) *ret = NULL; return 0;
}
static inline int pthread_sigmask(int how, const sigset_t* set, sigset_t* oldset) {
    return sigprocmask(how, set, oldset);
}
