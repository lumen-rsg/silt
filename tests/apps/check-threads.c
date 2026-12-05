#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void fail_msg(const char* name, int err) {
    fprintf(stderr, "check-threads: FAIL %s (err=%d)\n", name, err);
    exit(1);
}

#define CHECK(cond, name) do { if (!(cond)) fail_msg((name), errno); } while (0)

// 1. pthread_create / pthread_join / gettid / getpid
typedef struct {
    int index;
    pid_t main_pid;
    long tid;
} JoinArg;

static void* join_worker(void* p) {
    JoinArg* a = (JoinArg*)p;
    CHECK(getpid() == a->main_pid, "worker_getpid");
    a->tid = syscall(SYS_gettid);
    CHECK(a->tid > 0, "worker_gettid");
    return (void*)(uintptr_t)(100 + a->index);
}

static void test_join_and_ids(void) {
    pid_t pid = getpid();
    long main_tid = syscall(SYS_gettid);
    CHECK(pid > 0 && main_tid > 0, "main_ids");

    pthread_t th[4];
    JoinArg args[4];
    for (int i = 0; i < 4; i++) {
        args[i] = (JoinArg){ .index = i, .main_pid = pid, .tid = 0 };
        int rc = pthread_create(&th[i], NULL, join_worker, &args[i]);
        CHECK(rc == 0, "pthread_create_join");
    }
    for (int i = 0; i < 4; i++) {
        void* ret = NULL;
        int rc = pthread_join(th[i], &ret);
        CHECK(rc == 0, "pthread_join");
        CHECK((uintptr_t)ret == (uintptr_t)(100 + i), "join_retval");
        CHECK(args[i].tid != main_tid, "distinct_from_main_tid");
        for (int j = 0; j < i; j++) {
            CHECK(args[i].tid != args[j].tid, "distinct_worker_tids");
        }
    }
}

// 2. Detached threads (PTHREAD_CREATE_DETACHED + pthread_detach)
static pthread_mutex_t g_det_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_det_cv = PTHREAD_COND_INITIALIZER;
static int g_det_done = 0;

static void* detached_worker(void* p) {
    int detach_self = (int)(intptr_t)p;
    if (detach_self) {
        CHECK(pthread_detach(pthread_self()) == 0, "pthread_detach_self");
    }
    pthread_mutex_lock(&g_det_mu);
    g_det_done++;
    pthread_cond_signal(&g_det_cv);
    pthread_mutex_unlock(&g_det_mu);
    return NULL;
}

static void test_detached_threads(void) {
    g_det_done = 0;
    pthread_attr_t attr;
    CHECK(pthread_attr_init(&attr) == 0, "attr_init");
    CHECK(pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0, "attr_detached");

    for (int i = 0; i < 12; i++) {
        pthread_t t;
        int rc = pthread_create(&t, &attr, detached_worker, (void*)(intptr_t)0);
        CHECK(rc == 0, "create_detached_attr");
    }
    pthread_attr_destroy(&attr);

    for (int i = 0; i < 12; i++) {
        pthread_t t;
        int rc = pthread_create(&t, NULL, detached_worker, (void*)(intptr_t)1);
        CHECK(rc == 0, "create_detached_self");
    }

    pthread_mutex_lock(&g_det_mu);
    while (g_det_done < 24) {
        pthread_cond_wait(&g_det_cv, &g_det_mu);
    }
    pthread_mutex_unlock(&g_det_mu);
    // Give kernel reaper a brief moment to reclaim detached thread slots.
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
    nanosleep(&ts, NULL);
}

// 3. Mutex contention
static pthread_mutex_t g_cnt_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_cnt = 0;

static void* mutex_worker(void* p) {
    (void)p;
    for (int i = 0; i < 5000; i++) {
        pthread_mutex_lock(&g_cnt_mu);
        g_cnt++;
        pthread_mutex_unlock(&g_cnt_mu);
    }
    return NULL;
}

static void test_mutex_contention(void) {
    g_cnt = 0;
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_create(&th[i], NULL, mutex_worker, NULL) == 0, "mutex_create");
    }
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_join(th[i], NULL) == 0, "mutex_join");
    }
    CHECK(g_cnt == 20000, "mutex_sum");
}

// 4. Condvar signal, broadcast, timedwait
static pthread_mutex_t g_cv_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_cv_ready = 0;

static void* cond_waiter(void* p) {
    (void)p;
    pthread_mutex_lock(&g_cv_mu);
    while (!g_cv_ready) {
        pthread_cond_wait(&g_cv, &g_cv_mu);
    }
    pthread_mutex_unlock(&g_cv_mu);
    return NULL;
}

static void test_condvar(void) {
    g_cv_ready = 0;
    pthread_t th[3];
    for (int i = 0; i < 3; i++) {
        CHECK(pthread_create(&th[i], NULL, cond_waiter, NULL) == 0, "cv_create");
    }
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_REALTIME, &ts) == 0, "clock_gettime");
    ts.tv_nsec += 15000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_cv_mu);
    int trc = pthread_cond_timedwait(&g_cv, &g_cv_mu, &ts);
    CHECK(trc == ETIMEDOUT, "cv_timedwait_etimedout");
    g_cv_ready = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_cv_mu);

    for (int i = 0; i < 3; i++) {
        CHECK(pthread_join(th[i], NULL) == 0, "cv_join");
    }
}

// 5. rwlock, barrier, once, sem_t
static pthread_rwlock_t g_rw = PTHREAD_RWLOCK_INITIALIZER;
static pthread_barrier_t g_bar;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_once_count = 0;
static int g_rw_val = 0;
static sem_t g_sem;

static void once_init_fn(void) {
    __atomic_fetch_add(&g_once_count, 1, __ATOMIC_SEQ_CST);
}

static void* sync_worker(void* p) {
    int id = (int)(intptr_t)p;
    CHECK(pthread_once(&g_once, once_init_fn) == 0, "pthread_once");
    pthread_barrier_wait(&g_bar);
    if (id == 0) {
        CHECK(pthread_rwlock_wrlock(&g_rw) == 0, "rw_wrlock");
        g_rw_val = 77;
        CHECK(pthread_rwlock_unlock(&g_rw) == 0, "rw_wrunlock");
    }
    pthread_barrier_wait(&g_bar);
    CHECK(pthread_rwlock_rdlock(&g_rw) == 0, "rw_rdlock");
    CHECK(g_rw_val == 77, "rw_val");
    CHECK(pthread_rwlock_unlock(&g_rw) == 0, "rw_rdunlock");
    CHECK(sem_post(&g_sem) == 0, "sem_post");
    return NULL;
}

static void test_sync_primitives(void) {
    g_once = PTHREAD_ONCE_INIT;
    g_once_count = 0;
    g_rw_val = 0;
    CHECK(pthread_barrier_init(&g_bar, NULL, 4) == 0, "barrier_init");
    CHECK(sem_init(&g_sem, 0, 0) == 0, "sem_init");

    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_create(&th[i], NULL, sync_worker, (void*)(intptr_t)i) == 0, "sync_create");
    }
    for (int i = 0; i < 4; i++) {
        CHECK(sem_wait(&g_sem) == 0, "sem_wait");
    }
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_join(th[i], NULL) == 0, "sync_join");
    }
    CHECK(g_once_count == 1, "once_count");
    pthread_barrier_destroy(&g_bar);
    sem_destroy(&g_sem);
}

// 6. _Thread_local (.tdata + .tbss), pthread_key_create destructor, errno
static _Thread_local int g_tls_init = 42;
static _Thread_local int g_tls_bss = 0;
static pthread_key_t g_key;
static int g_dtor_calls = 0;

static void key_dtor(void* val) {
    (void)val;
    __atomic_fetch_add(&g_dtor_calls, 1, __ATOMIC_SEQ_CST);
}

static void* tls_worker(void* p) {
    int id = (int)(intptr_t)p;
    CHECK(g_tls_init == 42, "tls_init");
    CHECK(g_tls_bss == 0, "tls_bss");
    g_tls_init += id + 1;
    g_tls_bss = 100 + id;
    errno = 10 + id;
    CHECK(pthread_setspecific(g_key, (void*)(intptr_t)(id + 1)) == 0, "setspecific");
    sched_yield();
    CHECK(g_tls_init == 42 + id + 1, "tls_init_kept");
    CHECK(g_tls_bss == 100 + id, "tls_bss_kept");
    CHECK(errno == 10 + id, "errno_isolated");
    CHECK((int)(intptr_t)pthread_getspecific(g_key) == id + 1, "getspecific");
    return NULL;
}

static void test_tls_and_keys(void) {
    g_dtor_calls = 0;
    CHECK(pthread_key_create(&g_key, key_dtor) == 0, "key_create");
    errno = 0;

    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_create(&th[i], NULL, tls_worker, (void*)(intptr_t)i) == 0, "tls_create");
    }
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_join(th[i], NULL) == 0, "tls_join");
    }
    CHECK(g_tls_init == 42 && g_tls_bss == 0, "main_tls_untouched");
    CHECK(errno == 0, "main_errno_untouched");
    CHECK(g_dtor_calls == 4, "key_dtor_calls");
    CHECK(pthread_key_delete(g_key) == 0, "key_delete");
}

// 7. Concurrent malloc/free + pipe I/O
typedef struct {
    int rfd;
    int wfd;
} PipeCtx;

static void* pipe_malloc_writer(void* p) {
    PipeCtx* ctx = (PipeCtx*)p;
    for (int i = 0; i < 64; i++) {
        char* buf = (char*)malloc(128);
        CHECK(buf != NULL, "malloc_writer");
        memset(buf, (char)('A' + (i % 26)), 128);
        uint8_t byte = (uint8_t)i;
        ssize_t n = write(ctx->wfd, &byte, 1);
        CHECK(n == 1, "pipe_write");
        free(buf);
    }
    return NULL;
}

static void* pipe_malloc_reader(void* p) {
    PipeCtx* ctx = (PipeCtx*)p;
    for (int i = 0; i < 64; i++) {
        char* buf = (char*)malloc(128);
        CHECK(buf != NULL, "malloc_reader");
        uint8_t byte = 0;
        ssize_t n = read(ctx->rfd, &byte, 1);
        CHECK(n == 1 && byte == (uint8_t)i, "pipe_read");
        free(buf);
    }
    return NULL;
}

static void test_malloc_and_pipe(void) {
    int pfd[2] = { -1, -1 };
    CHECK(pipe(pfd) == 0, "pipe");
    PipeCtx ctx = { .rfd = pfd[0], .wfd = pfd[1] };
    pthread_t w, r;
    CHECK(pthread_create(&w, NULL, pipe_malloc_writer, &ctx) == 0, "pw_create");
    CHECK(pthread_create(&r, NULL, pipe_malloc_reader, &ctx) == 0, "pr_create");
    CHECK(pthread_join(w, NULL) == 0, "pw_join");
    CHECK(pthread_join(r, NULL) == 0, "pr_join");
    close(pfd[0]);
    close(pfd[1]);
}

// 8. fork() + pthread_exit() in leader while sibling completes
static void* fork_sibling(void* p) {
    int wfd = (int)(intptr_t)p;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 15000000L };
    nanosleep(&ts, NULL);
    const char msg = 'Z';
    if (write(wfd, &msg, 1) != 1) _exit(2);
    close(wfd);
    return NULL;
}

static void test_fork_leader_pthread_exit(void) {
    int pfd[2] = { -1, -1 };
    CHECK(pipe(pfd) == 0, "fork_pipe");
    pid_t pid = fork();
    CHECK(pid >= 0, "fork");
    if (pid == 0) {
        close(pfd[0]);
        pthread_t t;
        if (pthread_create(&t, NULL, fork_sibling, (void*)(intptr_t)pfd[1]) != 0) {
            _exit(3);
        }
        pthread_detach(t);
        pthread_exit(NULL);
    }
    close(pfd[1]);
    char ch = 0;
    ssize_t n = read(pfd[0], &ch, 1);
    close(pfd[0]);
    CHECK(n == 1 && ch == 'Z', "fork_sibling_pipe");
    int st = 0;
    pid_t wp = waitpid(pid, &st, 0);
    CHECK(wp == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork_waitpid");
}

int main(void) {
    printf("check-threads: 1 join_and_ids\n"); fflush(stdout);
    test_join_and_ids();
    printf("check-threads: 2 detached_threads\n"); fflush(stdout);
    test_detached_threads();
    printf("check-threads: 3 mutex_contention\n"); fflush(stdout);
    test_mutex_contention();
    printf("check-threads: 4 condvar\n"); fflush(stdout);
    test_condvar();
    printf("check-threads: 5 sync_primitives\n"); fflush(stdout);
    test_sync_primitives();
    printf("check-threads: 6 tls_and_keys\n"); fflush(stdout);
    test_tls_and_keys();
    printf("check-threads: 7 malloc_and_pipe\n"); fflush(stdout);
    test_malloc_and_pipe();
    printf("check-threads: 8 fork_leader_pthread_exit\n"); fflush(stdout);
    test_fork_leader_pthread_exit();
    printf("check-threads: PASS\n");
    return 0;
}
