#include "silt_sys_internal.h"

#include <limits.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>

static uint32_t g_sys_handle;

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
        static int g_rt_init;
        static uint64_t g_rt_base_ns;
        static uint64_t g_rt_base_mono_ns;
        if (__builtin_expect(__atomic_load_n(&g_rt_init, __ATOMIC_ACQUIRE) != 2, 0)) {
            uint64_t base_rt = 0;
            uint64_t base_mono = 0;
            uint32_t sys_h = system_handle();
            if (sys_h) {
                uint64_t rt = sys_rpc(sys_h, SYSTEM_RPC_REALTIME_NS, 0, 0);
                if ((int64_t)rt > 0) {
                    base_rt = rt;
                    base_mono = mono;
                }
            }
            if (base_rt == 0) {
                base_rt = 1796601600ULL * 1000000000ULL;
                base_mono = 0;
            }
            int expected = 0;
            if (__atomic_compare_exchange_n(&g_rt_init, &expected, 1, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                g_rt_base_ns = base_rt;
                g_rt_base_mono_ns = base_mono;
                __atomic_store_n(&g_rt_init, 2, __ATOMIC_RELEASE);
            } else {
                while (__atomic_load_n(&g_rt_init, __ATOMIC_ACQUIRE) != 2) {
                    sys_yield();
                }
            }
        }
        uint64_t delta = mono >= g_rt_base_mono_ns ? (mono - g_rt_base_mono_ns) : 0;
        ns = g_rt_base_ns + delta;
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

long silt_sys_nanosleep(const struct timespec* req, struct timespec* rem) {
    if (!req) return -EFAULT;
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    uint64_t ms = (uint64_t)req->tv_sec * 1000ULL
        + ((uint64_t)req->tv_nsec + 999999ULL) / 1000000ULL;
    if (ms == 0 && (req->tv_sec > 0 || req->tv_nsec > 0)) ms = 1;
    if (ms > 0) sys_sleep((uint32_t)(ms > UINT32_MAX ? UINT32_MAX : ms));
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

long silt_sys_setitimer(int which, const struct itimerval* new_v,
                        struct itimerval* old_v) {
    (void)which;
    (void)new_v;
    if (old_v) {
        size_t sz = sizeof(time_t) > sizeof(long)
            ? (4U * sizeof(long)) : sizeof(*old_v);
        memset(old_v, 0, sz);
    }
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
    (void)new_rlim;
    if (old_rlim) {
        struct rlimit r = { .rlim_cur = RLIM_INFINITY, .rlim_max = RLIM_INFINITY };
        if (resource == RLIMIT_NOFILE) {
            r.rlim_cur = SILT_SYS_FD_MAX;
            r.rlim_max = SILT_SYS_FD_MAX;
        } else if (resource == RLIMIT_STACK) {
            r.rlim_cur = 1024U * 1024U;
            r.rlim_max = 1024U * 1024U;
        }
        memcpy(old_rlim, &r, sizeof(r));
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
