#include "silt_sys_internal.h"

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
            }
        }
    }
    return g_counter_epoch;
}
#endif

uint64_t silt_sys_now_ns(void) {
#if defined(__aarch64__)
    uint64_t freq = read_cntfrq();
    if (__builtin_expect(freq != 0, 1)) {
        uint64_t ticks = read_cntpct() - read_counter_epoch(freq);
        uint64_t sec = ticks / freq;
        uint64_t rem = ticks % freq;
        return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
    }
#endif
    uint32_t sys_h = system_handle();
    if (!sys_h) return 0;
    uint64_t ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
    return ms * 1000000ULL;
}

long silt_sys_clock_gettime(clockid_t clk_id, struct timespec* tp) {
    if (!tp) return -EFAULT;
    if (clk_id != CLOCK_REALTIME && clk_id != CLOCK_MONOTONIC
        && clk_id != CLOCK_MONOTONIC_RAW && clk_id != CLOCK_MONOTONIC_COARSE
        && clk_id != CLOCK_REALTIME_COARSE && clk_id != CLOCK_BOOTTIME
        && clk_id != CLOCK_PROCESS_CPUTIME_ID && clk_id != CLOCK_THREAD_CPUTIME_ID) {
        return -EINVAL;
    }
    uint64_t mono = silt_sys_now_ns();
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

    uint8_t* out = (uint8_t*)buf;
    uint32_t sys_h = system_handle();
    if (sys_h) {
        size_t off = 0;
        while (off < buflen) {
            uint64_t word = sys_rpc(sys_h, SYSTEM_RPC_RANDOM, 0, 0);
            if (word == (uint64_t)-1) break;
            size_t chunk = buflen - off;
            if (chunk > sizeof(word)) chunk = sizeof(word);
            memcpy(out + off, &word, chunk);
            off += chunk;
        }
        if (off == buflen) return (long)buflen;
    }

    // Fallback xorshift64* seeded from uptime + pid
    uint64_t state = silt_sys_now_ns() ^ ((uint64_t)sys_getpid() << 32) ^ 0x9E3779B97F4A7C15ULL;
    if (state == 0) state = 0x123456789ABCDEF0ULL;
    for (size_t off = 0; off < buflen; off += sizeof(uint64_t)) {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        uint64_t val = state * 0x2545F4914F6CDD1DULL;
        size_t chunk = buflen - off;
        if (chunk > sizeof(val)) chunk = sizeof(val);
        memcpy(out + off, &val, chunk);
    }
    return (long)buflen;
}

long silt_sys_uname(struct utsname* buf) {
    if (!buf) return -EFAULT;
    memset(buf, 0, sizeof(*buf));
    strcpy(buf->sysname, "Silt");
    strcpy(buf->nodename, "silt");
    strcpy(buf->release, "0.1.0");
    strcpy(buf->version, "Neva-microkernel");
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
