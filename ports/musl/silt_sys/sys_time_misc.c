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

uint64_t silt_sys_now_ns(void) {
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
    uint64_t ns = 0;
    if (clk_id == CLOCK_REALTIME || clk_id == CLOCK_REALTIME_COARSE) {
        uint32_t sys_h = system_handle();
        if (sys_h) {
            uint64_t rt = sys_rpc(sys_h, SYSTEM_RPC_REALTIME_NS, 0, 0);
            if ((int64_t)rt > 0) {
                ns = rt;
            }
        }
        if (ns == 0) {
            ns = silt_sys_now_ns() + 1796601600ULL * 1000000000ULL;
        }
    } else {
        ns = silt_sys_now_ns();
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
        res->tv_nsec = 1000000L; // 1 ms tick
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
    if (old_v) memset(old_v, 0, sizeof(*old_v));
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
    strcpy(buf->machine, "aarch64");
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
