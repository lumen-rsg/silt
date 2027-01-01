#include "silt_sys_internal.h"

#include <limits.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>

static uint32_t g_sys_handle;
static SiltSysLock g_rt_lock;
static int g_rt_synced;
static uint64_t g_rt_base_ns;
static uint64_t g_rt_base_mono_ns;
static uint64_t g_rt_last_probe_mono_ns;
static volatile uint32_t g_sleep_event;

static SiltSysLock g_itimer_lock;
static int g_itimer_armed;
static uint64_t g_itimer_deadline_ns;
static uint64_t g_itimer_interval_ns;
static uint32_t g_itimer_wake_ev;
static int g_itimer_thread_started;

#define SILT_RT_FALLBACK_EPOCH_NS (1796601600ULL * 1000000000ULL)
#define SILT_RT_REFRESH_SYNCED_NS 1000000000ULL
#define SILT_RT_REFRESH_RETRY_NS  250000000ULL
#define SILT_RLIMIT_STACK_DEFAULT (4U * 1024U * 1024U)
#define SILT_RLIMIT_STACK_MAX     (8U * 1024U * 1024U)
static rlim_t g_rlimit_stack_cur = SILT_RLIMIT_STACK_DEFAULT;

static uint32_t system_handle(void) {
    if (g_sys_handle) return g_sys_handle;
    NevaStartupHandleV1 rec;
    if (neva_startup_find("system", &rec) == NEVA_STATUS_OK && rec.handle) {
        g_sys_handle = rec.handle;
    }
    return g_sys_handle;
}

#if defined(__aarch64__)
static inline uint64_t read_cntfrq(void) {
    static uint64_t g_cntfrq;
    uint64_t freq = __atomic_load_n(&g_cntfrq, __ATOMIC_RELAXED);
    if (__builtin_expect(freq == 0, 0)) {
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        if (freq != 0) __atomic_store_n(&g_cntfrq, freq, __ATOMIC_RELAXED);
    }
    return freq;
}

static inline uint64_t read_cntpct(void) {
    uint64_t ticks;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks;
}

static inline uint64_t read_cntpct_relaxed(void) {
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks;
}

static uint64_t read_counter_epoch(uint64_t freq) {
    static int g_epoch_init;
    static uint64_t g_counter_epoch;
    if (__builtin_expect(__atomic_load_n(&g_epoch_init, __ATOMIC_ACQUIRE) != 2, 0)) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_epoch_init, &expected, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            uint64_t ep = 0;
            uint32_t sys_h = system_handle();
            if (sys_h != 0) {
                ep = sys_rpc(sys_h, SYSTEM_RPC_COUNTER_EPOCH, 0, 0);
                if (ep == (uint64_t)-1) {
                    uint64_t raw = read_cntpct();
                    uint64_t up_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
                    uint64_t up_ticks = (up_ms / 1000ULL) * freq
                        + ((up_ms % 1000ULL) * freq) / 1000ULL;
                    ep = raw - up_ticks;
                }
            }
            g_counter_epoch = ep;
            __atomic_store_n(&g_epoch_init, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&g_epoch_init, __ATOMIC_ACQUIRE) != 2) {
                sys_yield();
            }
        }
    }
    return g_counter_epoch;
}
#endif

static uint64_t now_ns_mode(int coarse) {
#if defined(__aarch64__)
    uint64_t freq = read_cntfrq();
    if (__builtin_expect(freq != 0, 1)) {
        uint64_t raw = coarse ? read_cntpct_relaxed() : read_cntpct();
        uint64_t ticks = raw - read_counter_epoch(freq);
        uint64_t sec = ticks / freq;
        uint64_t rem = ticks % freq;
        return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
    }
#else
    (void)coarse;
#endif
    uint32_t sys_h = system_handle();
    if (!sys_h) return 0;
    uint64_t ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
    return ms * 1000000ULL;
}

uint64_t silt_sys_now_ns(void) {
    return now_ns_mode(0);
}

long silt_sys_clock_gettime(clockid_t clk_id, struct timespec* tp) {
    if (!tp) return -EFAULT;
    if (clk_id != CLOCK_REALTIME && clk_id != CLOCK_MONOTONIC
        && clk_id != CLOCK_MONOTONIC_RAW && clk_id != CLOCK_MONOTONIC_COARSE
        && clk_id != CLOCK_REALTIME_COARSE && clk_id != CLOCK_BOOTTIME
        && clk_id != CLOCK_PROCESS_CPUTIME_ID && clk_id != CLOCK_THREAD_CPUTIME_ID) {
        return -EINVAL;
    }
    int coarse = (clk_id == CLOCK_MONOTONIC_COARSE || clk_id == CLOCK_REALTIME_COARSE);
    uint64_t mono = now_ns_mode(coarse);
    uint64_t ns = mono;
    if (clk_id == CLOCK_REALTIME || clk_id == CLOCK_REALTIME_COARSE) {
        silt_sys_lock(&g_rt_lock);
        uint64_t base_rt = g_rt_base_ns;
        uint64_t base_mono = g_rt_base_mono_ns;
        uint64_t last_probe = g_rt_last_probe_mono_ns;
        int synced = g_rt_synced;
        silt_sys_unlock(&g_rt_lock);

        uint64_t interval = synced ? SILT_RT_REFRESH_SYNCED_NS : SILT_RT_REFRESH_RETRY_NS;
        int need_refresh = (base_rt == 0ULL)
            || (mono >= last_probe && (mono - last_probe) >= interval);
        if (need_refresh) {
            uint64_t fresh_rt = 0;
            uint32_t sys_h = system_handle();
            if (sys_h) {
                uint64_t rt = sys_rpc(sys_h, SYSTEM_RPC_REALTIME_NS, 0, 0);
                if ((int64_t)rt > 0) fresh_rt = rt;
            }
            uint64_t sample_mono = now_ns_mode(0);
            silt_sys_lock(&g_rt_lock);
            g_rt_last_probe_mono_ns = sample_mono;
            if (fresh_rt > 0ULL) {
                g_rt_base_ns = fresh_rt;
                g_rt_base_mono_ns = sample_mono;
                g_rt_synced = 1;
            } else if (g_rt_base_ns == 0ULL) {
                g_rt_base_ns = SILT_RT_FALLBACK_EPOCH_NS;
                g_rt_base_mono_ns = 0ULL;
            }
            base_rt = g_rt_base_ns;
            base_mono = g_rt_base_mono_ns;
            silt_sys_unlock(&g_rt_lock);
            mono = sample_mono;
        }
        uint64_t delta = mono >= base_mono ? (mono - base_mono) : 0ULL;
        ns = base_rt + delta;
    }
    tp->tv_sec = (time_t)(ns / 1000000000ULL);
    tp->tv_nsec = (long)(ns % 1000000000ULL);
    return 0;
}

long silt_sys_clock_getres(clockid_t clk_id, struct timespec* res) {
    if (clk_id != CLOCK_REALTIME && clk_id != CLOCK_MONOTONIC
        && clk_id != CLOCK_MONOTONIC_RAW && clk_id != CLOCK_MONOTONIC_COARSE
        && clk_id != CLOCK_REALTIME_COARSE && clk_id != CLOCK_BOOTTIME) {
        return -EINVAL;
    }
    if (res) {
        res->tv_sec = 0;
#if defined(__aarch64__)
        res->tv_nsec = 1000L;
#else
        res->tv_nsec = 1000000L; // 1 ms tick
#endif
    }
    return 0;
}

static uint32_t sleep_event_handle(void) {
    uint32_t ev = __atomic_load_n(&g_sleep_event, __ATOMIC_ACQUIRE);
    if (__builtin_expect(ev != NEVA_INVALID_HANDLE, 1)) return ev;
    int64_t created = sys_event_create(0, UINT64_MAX);
    if (created <= 0 || created > UINT32_MAX) return NEVA_INVALID_HANDLE;
    uint32_t fresh = (uint32_t)created;
    (void)sys_handle_set_flags(fresh, HANDLE_FLAG_CLOEXEC);
    uint32_t expected = NEVA_INVALID_HANDLE;
    if (!__atomic_compare_exchange_n(&g_sleep_event, &expected, fresh, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        (void)sys_handle_close(fresh);
        return expected;
    }
    return fresh;
}

long silt_sys_nanosleep(const struct timespec* req, struct timespec* rem) {
    if (!req) return -EFAULT;
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    if (req->tv_sec == 0 && req->tv_nsec == 0) {
        if (rem) {
            rem->tv_sec = 0;
            rem->tv_nsec = 0;
        }
        return 0;
    }
    uint64_t dur_ns;
    if ((uint64_t)req->tv_sec >= (UINT64_MAX - 1000000000ULL) / 1000000000ULL) {
        dur_ns = UINT64_MAX - 1ULL;
    } else {
        dur_ns = (uint64_t)req->tv_sec * 1000000000ULL + (uint64_t)req->tv_nsec;
    }
    uint64_t epoch = sys_signal_epoch();
    uint64_t now = silt_sys_now_ns();
    uint64_t deadline = (UINT64_MAX - now < dur_ns) ? UINT64_MAX : (now + dur_ns);
    uint32_t ev = sleep_event_handle();
    if (ev != NEVA_INVALID_HANDLE) {
        NevaStatus st = sys_event_wait_epoch(ev, deadline, epoch);
        if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
            if (rem) {
                uint64_t after = silt_sys_now_ns();
                uint64_t left = (deadline != UINT64_MAX && deadline > after)
                    ? (deadline - after) : 0ULL;
                rem->tv_sec = (time_t)(left / 1000000000ULL);
                rem->tv_nsec = (long)(left % 1000000000ULL);
            }
            return -EINTR;
        }
    } else {
        uint64_t ms = (dur_ns + 999999ULL) / 1000000ULL;
        if (ms > 0ULL) sys_sleep((uint32_t)(ms > UINT32_MAX ? UINT32_MAX : ms));
    }
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    return 0;
}

long silt_sys_clock_nanosleep(clockid_t clk_id, int flags,
                              const struct timespec* req, struct timespec* rem) {
    if (!req) return -EFAULT;
    if (clk_id != CLOCK_REALTIME && clk_id != CLOCK_MONOTONIC
        && clk_id != CLOCK_BOOTTIME) {
        return -EINVAL;
    }
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    if ((flags & TIMER_ABSTIME) != 0) {
        struct timespec now = { 0 };
        (void)silt_sys_clock_gettime(clk_id, &now);
        int64_t diff_sec = (int64_t)req->tv_sec - (int64_t)now.tv_sec;
        int64_t diff_nsec = (int64_t)req->tv_nsec - (int64_t)now.tv_nsec;
        if (diff_nsec < 0) {
            diff_sec--;
            diff_nsec += 1000000000L;
        }
        if (diff_sec < 0 || (diff_sec == 0 && diff_nsec <= 0)) return 0;
        struct timespec rel = { .tv_sec = diff_sec, .tv_nsec = diff_nsec };
        return silt_sys_nanosleep(&rel, rem);
    }
    return silt_sys_nanosleep(req, rem);
}

long silt_sys_gettimeofday(struct timeval* tv, void* tz) {
    (void)tz;
    if (!tv) return -EFAULT;
    struct timespec ts = { 0 };
    (void)silt_sys_clock_gettime(CLOCK_REALTIME, &ts);
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = (suseconds_t)(ts.tv_nsec / 1000L);
    return 0;
}

static void read_itimerval_abi(const void* src, int64_t* isec, int64_t* iusec,
                               int64_t* vsec, int64_t* vusec) {
    if (sizeof(time_t) > sizeof(long)) {
        long raw[4];
        memcpy(raw, src, sizeof(raw));
        *isec = (int64_t)raw[0];
        *iusec = (int64_t)raw[1];
        *vsec = (int64_t)raw[2];
        *vusec = (int64_t)raw[3];
    } else {
        struct itimerval iv;
        memcpy(&iv, src, sizeof(iv));
        *isec = (int64_t)iv.it_interval.tv_sec;
        *iusec = (int64_t)iv.it_interval.tv_usec;
        *vsec = (int64_t)iv.it_value.tv_sec;
        *vusec = (int64_t)iv.it_value.tv_usec;
    }
}

static void write_itimerval_abi(void* dst, uint64_t interval_ns, uint64_t rem_ns) {
    uint64_t isec = interval_ns / 1000000000ULL;
    uint64_t iusec = (interval_ns % 1000000000ULL) / 1000ULL;
    uint64_t vsec = rem_ns / 1000000000ULL;
    uint64_t vusec = (rem_ns % 1000000000ULL + 999ULL) / 1000ULL;
    if (vusec >= 1000000ULL) {
        vsec++;
        vusec -= 1000000ULL;
    }
    if (sizeof(time_t) > sizeof(long)) {
        long raw[4] = {
            (long)isec, (long)iusec, (long)vsec, (long)vusec,
        };
        memcpy(dst, raw, sizeof(raw));
    } else {
        struct itimerval iv;
        iv.it_interval.tv_sec = (time_t)isec;
        iv.it_interval.tv_usec = (suseconds_t)iusec;
        iv.it_value.tv_sec = (time_t)vsec;
        iv.it_value.tv_usec = (suseconds_t)vusec;
        memcpy(dst, &iv, sizeof(iv));
    }
}

static void __attribute__((noreturn)) itimer_watcher_entry(void* arg) {
    (void)arg;
    // Block all signals on this internal daemon thread so SIGALRM and user
    // signals are always delivered to application threads with full musl TLS.
    (void)silt_neva_signal_mask(0 /* SIG_BLOCK */, ~0ULL);
    for (;;) {
        silt_sys_lock(&g_itimer_lock);
        uint32_t wake_ev = g_itimer_wake_ev;
        silt_sys_unlock(&g_itimer_lock);
        if (!wake_ev) sys_thread_exit(0, 0, 0);

        while (sys_event_wait(wake_ev, 0, EVENT_WAIT_NONBLOCK) == NEVA_STATUS_OK) {}

        silt_sys_lock(&g_itimer_lock);
        int armed = g_itimer_armed;
        uint64_t deadline = g_itimer_deadline_ns;
        int fire = 0;
        if (armed) {
            uint64_t now = silt_sys_now_ns();
            if (now >= deadline) {
                fire = 1;
                if (g_itimer_interval_ns > 0ULL) {
                    uint64_t next_dl = deadline + g_itimer_interval_ns;
                    if (next_dl <= now) next_dl = now + g_itimer_interval_ns;
                    g_itimer_deadline_ns = next_dl;
                } else {
                    g_itimer_armed = 0;
                    g_itimer_deadline_ns = 0ULL;
                }
            }
        }
        silt_sys_unlock(&g_itimer_lock);

        if (fire) {
            (void)silt_sys_kill((pid_t)sys_getpid(), SIGALRM);
            continue;
        }
        (void)sys_event_wait(
            wake_ev, armed ? deadline : NEVA_DEADLINE_INFINITE, 0);
    }
}

static int itimer_ensure_watcher_locked(void) {
    if (g_itimer_thread_started) return 0;
    if (!g_itimer_wake_ev) {
        int64_t ev = sys_event_create(0, UINT64_MAX);
        if (ev <= 0 || ev > UINT32_MAX) return -ENOMEM;
        g_itimer_wake_ev = (uint32_t)ev;
        (void)sys_handle_set_flags(g_itimer_wake_ev, HANDLE_FLAG_CLOEXEC);
    }
    const size_t stack_bytes = 4U * USER_PAGE_SIZE;
    int64_t stack_map = sys_mmap_raw(
        NULL, stack_bytes, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
        NEVA_INVALID_HANDLE, 0);
    if (stack_map < (int64_t)USER_MMAP_BASE) return -ENOMEM;
    uintptr_t sp = ((uintptr_t)stack_map + stack_bytes) & ~(uintptr_t)15U;
    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .flags = 0,
        .entry = (uintptr_t)itimer_watcher_entry,
        .stack = sp,
        .arg = 0,
        .tls_base = 0,
        .parent_tid_va = 0,
        .clear_tid_va = 0,
    };
    int64_t tid = sys_thread_create(&req);
    if (tid <= 0) {
        (void)sys_munmap((void*)(uintptr_t)stack_map, stack_bytes);
        return -EAGAIN;
    }
    g_itimer_thread_started = 1;
    return 0;
}

long silt_sys_getitimer(int which, void* old_v) {
    if (which != ITIMER_REAL && which != ITIMER_VIRTUAL && which != ITIMER_PROF) {
        return -EINVAL;
    }
    if (!old_v) return -EFAULT;
    if (which != ITIMER_REAL) {
        write_itimerval_abi(old_v, 0ULL, 0ULL);
        return 0;
    }
    silt_sys_lock(&g_itimer_lock);
    int armed = g_itimer_armed;
    uint64_t deadline = g_itimer_deadline_ns;
    uint64_t interval = g_itimer_interval_ns;
    silt_sys_unlock(&g_itimer_lock);

    uint64_t rem = 0ULL;
    if (armed) {
        uint64_t now = silt_sys_now_ns();
        rem = deadline > now ? (deadline - now) : 1000ULL;
    }
    write_itimerval_abi(old_v, interval, rem);
    return 0;
}

long silt_sys_setitimer(int which, const void* new_v, void* old_v) {
    if (which != ITIMER_REAL && which != ITIMER_VIRTUAL && which != ITIMER_PROF) {
        return -EINVAL;
    }
    int64_t isec = 0, iusec = 0, vsec = 0, vusec = 0;
    if (new_v) {
        read_itimerval_abi(new_v, &isec, &iusec, &vsec, &vusec);
        if (isec < 0 || vsec < 0
            || iusec < 0 || iusec >= 1000000
            || vusec < 0 || vusec >= 1000000) {
            return -EINVAL;
        }
    }
    if (which != ITIMER_REAL) {
        if (old_v) write_itimerval_abi(old_v, 0ULL, 0ULL);
        return 0;
    }

    uint64_t now = silt_sys_now_ns();
    uint64_t new_val_ns = (uint64_t)vsec * 1000000000ULL + (uint64_t)vusec * 1000ULL;
    uint64_t new_int_ns = (uint64_t)isec * 1000000000ULL + (uint64_t)iusec * 1000ULL;

    silt_sys_lock(&g_itimer_lock);
    uint64_t prev_interval = g_itimer_interval_ns;
    uint64_t prev_rem = 0ULL;
    if (g_itimer_armed) {
        prev_rem = g_itimer_deadline_ns > now ? (g_itimer_deadline_ns - now) : 1000ULL;
    }
    int start_rc = 0;
    if (new_v) {
        if (new_val_ns > 0ULL) {
            start_rc = itimer_ensure_watcher_locked();
            if (start_rc == 0) {
                g_itimer_armed = 1;
                g_itimer_deadline_ns = (UINT64_MAX - now < new_val_ns)
                    ? UINT64_MAX : (now + new_val_ns);
                g_itimer_interval_ns = new_int_ns;
            }
        } else {
            g_itimer_armed = 0;
            g_itimer_deadline_ns = 0ULL;
            g_itimer_interval_ns = 0ULL;
        }
    }
    uint32_t wake_ev = g_itimer_wake_ev;
    silt_sys_unlock(&g_itimer_lock);

    if (start_rc < 0) return start_rc;
    if (wake_ev) (void)sys_event_signal(wake_ev, 1);
    if (old_v) write_itimerval_abi(old_v, prev_interval, prev_rem);
    return 0;
}

long silt_sys_getrandom(void* buf, size_t buflen, unsigned int flags) {
    if ((flags & ~(GRND_NONBLOCK | GRND_RANDOM)) != 0) return -EINVAL;
    if (!buf && buflen > 0) return -EFAULT;
    if (buflen == 0) return 0;

    uint32_t sys_h = system_handle();
    if (!sys_h) return -ENOSYS;

    static int g_entropy_ready;
    if (!__atomic_load_n(&g_entropy_ready, __ATOMIC_ACQUIRE)) {
        int64_t status = (int64_t)sys_rpc(sys_h, SYSTEM_RPC_ENTROPY_STATUS, 0, 0);
        if (status < 0) {
            return status == NEVA_STATUS_NOT_SUPPORTED ? -ENOSYS : -EIO;
        }
        if (((uint64_t)status & NEVA_ENTROPY_STATUS_READY) == 0) {
            return (flags & GRND_NONBLOCK) ? -EAGAIN : -EIO;
        }
        __atomic_store_n(&g_entropy_ready, 1, __ATOMIC_RELEASE);
    }

    size_t bounded = buflen > (size_t)LONG_MAX ? (size_t)LONG_MAX : buflen;
    uint8_t* out = (uint8_t*)buf;
    size_t off = 0;
    while (off < bounded) {
        size_t chunk = bounded - off;
        if (chunk > NEVA_SYSTEM_ENTROPY_MAX) chunk = NEVA_SYSTEM_ENTROPY_MAX;
        int64_t filled = (int64_t)sys_rpc(
            sys_h, SYSTEM_RPC_ENTROPY,
            (uint64_t)(uintptr_t)(out + off), (uint64_t)chunk);
        if (filled <= 0 || (size_t)filled > chunk) {
            if (off > 0) {
                volatile uint8_t* vp = (volatile uint8_t*)out;
                for (size_t i = 0; i < off; i++) vp[i] = 0;
            }
            if (filled == NEVA_STATUS_FAULT) return -EFAULT;
            if (filled == NEVA_STATUS_NOT_SUPPORTED) return -ENOSYS;
            return -EIO;
        }
        off += (size_t)filled;
    }
    return (long)off;
}

static SiltSysLock g_hostname_lock;
static int g_hostname_loaded;
static char g_hostname[65] = "silt";
static volatile uint32_t g_cached_cpu_count;

void silt_sys_time_after_fork_child(void) {
    silt_sys_lock_reset(&g_hostname_lock);
    silt_sys_lock_reset(&g_rt_lock);
    silt_sys_lock_reset(&g_itimer_lock);
    // POSIX: interval timers are NOT inherited across fork().
    g_itimer_armed = 0;
    g_itimer_deadline_ns = 0ULL;
    g_itimer_interval_ns = 0ULL;
    g_itimer_thread_started = 0;
    if (g_itimer_wake_ev) {
        (void)sys_handle_close(g_itimer_wake_ev);
        g_itimer_wake_ev = NEVA_INVALID_HANDLE;
    }
    uint32_t sev = __atomic_exchange_n(
        &g_sleep_event, NEVA_INVALID_HANDLE, __ATOMIC_ACQ_REL);
    if (sev != NEVA_INVALID_HANDLE) (void)sys_handle_close(sev);
}

uint32_t silt_sys_cached_cpu_count(void) {
    uint32_t cached = __atomic_load_n(&g_cached_cpu_count, __ATOMIC_ACQUIRE);
    if (__builtin_expect(cached != 0U, 1)) return cached;
    uint32_t cpus = 0U;
    uint32_t sys_h = system_handle();
    NevaCpuStatsV1 stats = { 0 };
    if (sys_h != 0
        && (int64_t)sys_rpc(sys_h, SYSTEM_RPC_CPU_STATS,
                            (uint64_t)(uintptr_t)&stats, sizeof(stats)) == 0
        && stats.magic == NEVA_CPU_STATS_MAGIC
        && stats.cpu_count > 0U && stats.cpu_count <= 64U) {
        cpus = stats.cpu_count;
        __atomic_store_n(&g_cached_cpu_count, cpus, __ATOMIC_RELEASE);
    }
    return cpus;
}

static void load_hostname_from_etc(void) {
    char tmp[65];
    size_t len = 0;
    int valid = 0;
    long fd = silt_sys_openat(AT_FDCWD, "/etc/hostname", O_RDONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        long got = silt_sys_read((int)fd, tmp, sizeof(tmp) - 1U);
        (void)silt_sys_close((int)fd);
        if (got > 0) {
            len = (size_t)got;
            while (len > 0U && (tmp[len - 1U] == '\n' || tmp[len - 1U] == '\r'
                                || tmp[len - 1U] == ' ' || tmp[len - 1U] == '\t')) {
                len--;
            }
            if (len > 0U && len < sizeof(g_hostname)) {
                valid = 1;
                for (size_t i = 0; i < len; i++) {
                    unsigned char c = (unsigned char)tmp[i];
                    if (c < 0x21U || c > 0x7EU) { valid = 0; break; }
                }
            }
        }
    }
    silt_sys_lock(&g_hostname_lock);
    if (!g_hostname_loaded) {
        if (valid) {
            memcpy(g_hostname, tmp, len);
            g_hostname[len] = '\0';
        }
        __atomic_store_n(&g_hostname_loaded, 1, __ATOMIC_RELEASE);
    }
    silt_sys_unlock(&g_hostname_lock);
}

long silt_sys_sethostname(const char* name, size_t len) {
    if (neva_geteuid() != 0) return -EPERM;
    if (!name && len > 0) return -EFAULT;
    if (len > 64U) return -EINVAL;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '\0' || c == '\n' || c == '\r') return -EINVAL;
    }
    silt_sys_lock(&g_hostname_lock);
    if (len > 0) memcpy(g_hostname, name, len);
    g_hostname[len] = '\0';
    g_hostname_loaded = 1;
    silt_sys_unlock(&g_hostname_lock);
    return 0;
}

long silt_sys_uname(struct utsname* buf) {
    if (!buf) return -EFAULT;
    memset(buf, 0, sizeof(*buf));
    if (!__atomic_load_n(&g_hostname_loaded, __ATOMIC_ACQUIRE)) {
        load_hostname_from_etc();
    }
    strcpy(buf->sysname, "Silt");
    silt_sys_lock(&g_hostname_lock);
    size_t hlen = strlen(g_hostname);
    if (hlen >= sizeof(buf->nodename)) hlen = sizeof(buf->nodename) - 1U;
    memcpy(buf->nodename, g_hostname, hlen);
    buf->nodename[hlen] = '\0';
    silt_sys_unlock(&g_hostname_lock);

    strcpy(buf->release, "0.1.0");
    uint32_t cpus = silt_sys_cached_cpu_count();
    if (cpus > 0U) {
        static const char prefix[] = "Neva-microkernel SMP ";
        memcpy(buf->version, prefix, sizeof(prefix) - 1U);
        size_t pos = sizeof(prefix) - 1U;
        if (cpus >= 10U) buf->version[pos++] = (char)('0' + (cpus / 10U));
        buf->version[pos++] = (char)('0' + (cpus % 10U));
        buf->version[pos] = '\0';
    } else {
        strcpy(buf->version, "Neva-microkernel");
    }
#if defined(__mips__)
    strcpy(buf->machine, "mips");
#else
    strcpy(buf->machine, "aarch64");
#endif
    return 0;
}

long silt_sys_prlimit64(pid_t pid, unsigned int resource, const void* new_rlim,
                        void* old_rlim) {
    (void)pid;
    if (old_rlim) {
        struct rlimit r = { .rlim_cur = RLIM_INFINITY, .rlim_max = RLIM_INFINITY };
        if (resource == RLIMIT_NOFILE) {
            r.rlim_cur = SILT_SYS_FD_MAX;
            r.rlim_max = SILT_SYS_FD_MAX;
        } else if (resource == RLIMIT_STACK) {
            r.rlim_cur = g_rlimit_stack_cur;
            r.rlim_max = SILT_RLIMIT_STACK_MAX;
        }
        memcpy(old_rlim, &r, sizeof(r));
    }
    if (new_rlim && resource == RLIMIT_STACK) {
        struct rlimit nr;
        memcpy(&nr, new_rlim, sizeof(nr));
        if (nr.rlim_cur > nr.rlim_max) return -EINVAL;
        if (nr.rlim_cur != RLIM_INFINITY && nr.rlim_cur <= SILT_RLIMIT_STACK_MAX) {
            g_rlimit_stack_cur = nr.rlim_cur;
        }
    }
    return 0;
}

#define SILT_INITD_POWEROFF 3U
#define SILT_INITD_REBOOT   4U
#define SILT_INITD_HALT     5U
#define SILT_POWER_FORCE    1U

long silt_sys_reboot(int magic1, int magic2, int cmd, void* arg) {
    if ((uint32_t)magic1 != 0xfee1deadU) return -EINVAL;
    if (magic2 != 672274793 && magic2 != 85072278
        && magic2 != 369367448 && magic2 != 537993216) {
        return -EINVAL;
    }

    uint32_t method;
    switch ((uint32_t)cmd) {
        case 0x4321fedcU: // RB_POWER_OFF
            method = SILT_INITD_POWEROFF;
            break;
        case 0xcdef0123U: // RB_HALT_SYSTEM
            method = SILT_INITD_HALT;
            break;
        case 0x01234567U: // RB_AUTOBOOT
        case 0xa1b2c3d4U: // LINUX_REBOOT_CMD_RESTART2
            method = SILT_INITD_REBOOT;
            break;
        default:
            return -EINVAL;
    }

    uint64_t flags = 0;
    if (arg != NULL && strcmp((const char*)arg, "force") == 0) {
        flags = SILT_POWER_FORCE;
    }

    NevaStartupHandleV1 rec;
    uint32_t power_h = NEVA_INVALID_HANDLE;
    int close_power = 0;
    if (neva_startup_find("power", &rec) == NEVA_STATUS_OK && rec.handle) {
        power_h = rec.handle;
    } else {
        static const char power_name[] = "power";
        uint32_t named_h = sys_ns_lookup("named");
        if (named_h != NEVA_INVALID_HANDLE) {
            NevaServiceResult lookup = sys_service_call(
                named_h, NAMED_RPC_LOOKUP,
                (uint64_t)(uintptr_t)power_name, 0,
                NEVA_INVALID_HANDLE, (uint32_t)sizeof(power_name),
                NEVA_DEADLINE_INFINITE);
            (void)sys_handle_close(named_h);
            if (lookup.status == NEVA_STATUS_OK && lookup.handle) {
                power_h = lookup.handle;
                close_power = 1;
            }
        }
    }
    if (!power_h) return -EPERM;

    NevaServiceResult res = sys_service_call(
        power_h, method, flags, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (close_power) (void)sys_handle_close(power_h);
    if (res.status == NEVA_STATUS_OK) return 0;
    if (res.status == NEVA_STATUS_ACCESS_DENIED) return -EPERM;
    if (res.status == NEVA_STATUS_BUSY) return -EBUSY;
    return -EIO;
}
