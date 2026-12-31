#include "libneva.h"
#include "silt_internal.h"
#include "system.h"
#include "time-helpers.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
extern uint64_t silt_arch_cntfrq(void);
extern uint64_t silt_arch_cntpct(void);
#endif

static uint64_t mul_div_u64(uint64_t a, uint64_t b, uint64_t c) {
    // Compute (a * b) / c using pure 64-bit arithmetic without libgcc helpers.
    if (a == 0 || b == 0) return 0;
    if (a <= UINT64_MAX / b) return (a * b) / c;
    uint64_t a_lo = (uint32_t)a, a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b, b_hi = b >> 32;
    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;
    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    uint64_t lo = (p0 & 0xffffffffULL) | (mid << 32);
    uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    uint64_t quot = 0;
    uint64_t rem = 0;
    for (int i = 0; i < 128; i++) {
        uint64_t msb = hi >> 63;
        hi = (hi << 1) | (lo >> 63);
        lo <<= 1;
        int overflow = (rem >> 63) != 0;
        rem = (rem << 1) | msb;
        quot <<= 1;
        if (overflow || rem >= c) {
            rem -= c;
            quot |= 1ULL;
        }
    }
    return quot;
}

static uint32_t g_time_sys_handle;
static uint64_t g_time_counter_freq;
static int g_time_freq_probed;
#if defined(__aarch64__)
static uint64_t g_time_counter_epoch;
static int g_time_epoch_probed;
#endif
static uint64_t g_rt_base_ns;
static uint64_t g_rt_base_mono_ns;
static int g_rt_probed;
static uint32_t g_sleep_event;

static uint32_t time_system_handle(void) {
    if (g_time_sys_handle) return g_time_sys_handle;
    NevaStartupHandleV1 record;
    if (neva_startup_find("system", &record) == NEVA_STATUS_OK && record.handle) {
        g_time_sys_handle = record.handle;
    }
    return g_time_sys_handle;
}

uint64_t silt_monotonic_ns(void) {
#if defined(__aarch64__)
    if (!g_time_freq_probed) {
        uint64_t freq = silt_arch_cntfrq();
        if (freq != 0) g_time_counter_freq = freq;
        g_time_freq_probed = 1;
    }
    if (g_time_counter_freq != 0) {
        if (!g_time_epoch_probed) {
            uint32_t sys_h = time_system_handle();
            uint64_t ep = 0;
            if (sys_h != 0) {
                ep = sys_rpc(sys_h, SYSTEM_RPC_COUNTER_EPOCH, 0, 0);
                if (ep == (uint64_t)-1) {
                    uint64_t raw = silt_arch_cntpct();
                    uint64_t up_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
                    uint64_t up_ticks = (up_ms / 1000ULL) * g_time_counter_freq
                        + ((up_ms % 1000ULL) * g_time_counter_freq) / 1000ULL;
                    ep = raw - up_ticks;
                }
            }
            g_time_counter_epoch = ep;
            g_time_epoch_probed = 1;
        }
        uint64_t ticks = silt_arch_cntpct() - g_time_counter_epoch;
        uint64_t sec = ticks / g_time_counter_freq;
        uint64_t rem = ticks % g_time_counter_freq;
        uint64_t nsec = mul_div_u64(rem, 1000000000ULL, g_time_counter_freq);
        if (sec > UINT64_MAX / 1000000000ULL) return UINT64_MAX;
        uint64_t base = sec * 1000000000ULL;
        return base > UINT64_MAX - nsec ? UINT64_MAX : base + nsec;
    }
#endif
    uint32_t sys_h = time_system_handle();
    if (!sys_h) return 0;
    if (!g_time_freq_probed) {
        uint64_t freq = sys_rpc(sys_h, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0);
        if (freq != 0 && freq != (uint64_t)-1) g_time_counter_freq = freq;
        g_time_freq_probed = 1;
    }
    if (g_time_counter_freq != 0) {
        uint64_t ticks = sys_rpc(sys_h, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
        if (ticks != (uint64_t)-1) {
            uint64_t sec = ticks / g_time_counter_freq;
            uint64_t rem = ticks % g_time_counter_freq;
            uint64_t nsec = mul_div_u64(rem, 1000000000ULL, g_time_counter_freq);
            if (sec > UINT64_MAX / 1000000000ULL) return UINT64_MAX;
            uint64_t base = sec * 1000000000ULL;
            return base > UINT64_MAX - nsec ? UINT64_MAX : base + nsec;
        }
    }
    uint64_t uptime_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
    if (uptime_ms == (uint64_t)-1) return 0;
    return uptime_ms > UINT64_MAX / 1000000ULL ? UINT64_MAX : uptime_ms * 1000000ULL;
}

static uint64_t silt_realtime_ns(void) {
    uint64_t mono = silt_monotonic_ns();
    if (!g_rt_probed) {
        uint32_t sys_h = time_system_handle();
        if (sys_h) {
            uint64_t rt = sys_rpc(sys_h, SYSTEM_RPC_REALTIME_NS, 0, 0);
            if ((int64_t)rt > 0) {
                g_rt_base_ns = rt;
                g_rt_base_mono_ns = mono;
            }
        }
        g_rt_probed = 1;
    }
    if (g_rt_base_ns != 0) {
        uint64_t delta = mono >= g_rt_base_mono_ns ? (mono - g_rt_base_mono_ns) : 0;
        return delta > UINT64_MAX - g_rt_base_ns ? UINT64_MAX : g_rt_base_ns + delta;
    }
    return mono;
}

int silt_sleep_until_ns(uint64_t target, uint64_t epoch) {
    uint64_t now = silt_monotonic_ns();
    while (now < target) {
        if (!g_sleep_event) {
            int64_t ev = sys_event_create(0, 1);
            if (ev > 0 && ev <= UINT32_MAX) {
                (void)sys_handle_set_flags((uint32_t)ev, HANDLE_FLAG_CLOEXEC);
                g_sleep_event = (uint32_t)ev;
            }
        }
        if (g_sleep_event) {
            NevaStatus st = sys_event_wait_epoch(g_sleep_event, target, epoch);
            if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
                return -1;
            }
            if (st == NEVA_STATUS_TIMED_OUT) return 0;
            if (st == NEVA_STATUS_BAD_HANDLE) {
                g_sleep_event = 0;
                continue;
            }
        } else {
            uint64_t remaining_ns = target - now;
            uint64_t rem_ms = (remaining_ns + 999999ULL) / 1000000ULL;
            if (rem_ms == 0) rem_ms = 1;
            sys_sleep(rem_ms > 60000ULL ? 60000ULL : rem_ms);
            if (sys_signal_epoch() != epoch) return -1;
        }
        now = silt_monotonic_ns();
    }
    return 0;
}

int clock_gettime(clockid_t clock_id, struct timespec* ts) {
    if (!ts) { errno = EFAULT; return -1; }
    if (clock_id != CLOCK_MONOTONIC && clock_id != CLOCK_REALTIME) {
        errno = EINVAL;
        return -1;
    }
    uint64_t ns = (clock_id == CLOCK_REALTIME)
        ? silt_realtime_ns() : silt_monotonic_ns();
    ts->tv_sec = (time_t)(ns / 1000000000ULL);
    ts->tv_nsec = (long)(ns % 1000000000ULL);
    return 0;
}

int nanosleep(const struct timespec* req, struct timespec* rem) {
    if (!req) { errno = EFAULT; return -1; }
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    if (req->tv_sec == 0 && req->tv_nsec == 0) return 0;

    uint64_t now = silt_monotonic_ns();
    uint64_t duration_ns;
    uint64_t sec = (uint64_t)req->tv_sec;
    if (sec > (UINT64_MAX - (uint64_t)req->tv_nsec) / 1000000000ULL) {
        duration_ns = UINT64_MAX;
    } else {
        duration_ns = sec * 1000000000ULL + (uint64_t)req->tv_nsec;
    }
    uint64_t target = duration_ns > UINT64_MAX - now ? UINT64_MAX : now + duration_ns;
    uint64_t epoch = sys_signal_epoch();

    if (silt_sleep_until_ns(target, epoch) < 0) {
        if (rem) {
            now = silt_monotonic_ns();
            uint64_t left = target > now ? target - now : 0;
            rem->tv_sec = (time_t)(left / 1000000000ULL);
            rem->tv_nsec = (long)(left % 1000000000ULL);
        }
        errno = EINTR;
        return -1;
    }
    return 0;
}

unsigned int sleep(unsigned int seconds) {
    struct timespec req = { .tv_sec = (time_t)seconds, .tv_nsec = 0 };
    struct timespec rem = { 0, 0 };
    if (nanosleep(&req, &rem) < 0 && errno == EINTR) {
        return (unsigned int)rem.tv_sec + (rem.tv_nsec > 0 ? 1U : 0U);
    }
    return 0;
}

int usleep(useconds_t usec) {
    struct timespec req = {
        .tv_sec = (time_t)(usec / 1000000U),
        .tv_nsec = (long)((usec % 1000000U) * 1000U),
    };
    return nanosleep(&req, NULL);
}

static struct itimerval g_itimer_real;

int setitimer(int which, const struct itimerval* restrict new_value,
              struct itimerval* restrict old_value) {
    if (which != ITIMER_REAL) {
        errno = EINVAL;
        return -1;
    }
    if (!new_value) {
        errno = EFAULT;
        return -1;
    }
    if (new_value->it_value.tv_sec < 0 || new_value->it_value.tv_usec < 0
        || new_value->it_value.tv_usec >= 1000000L
        || new_value->it_interval.tv_sec < 0 || new_value->it_interval.tv_usec < 0
        || new_value->it_interval.tv_usec >= 1000000L) {
        errno = EINVAL;
        return -1;
    }
    if (old_value) *old_value = g_itimer_real;
    g_itimer_real = *new_value;
    return 0;
}

static SiltTzInfo g_tz = { .std_name = "UTC", .utcoff = 0 };
static struct tm g_gmtime_buf;
static struct tm g_localtime_buf;

char* tzname[2] = { "UTC", "UTC" };
long timezone = 0;
int daylight = 0;

void tzset(void) {
    silt_parse_tz(getenv("TZ"), &g_tz);
    tzname[0] = g_tz.std_name;
    tzname[1] = g_tz.std_name;
    timezone = -g_tz.utcoff;
    daylight = 0;
}

time_t time(time_t* tloc) {
    struct timespec ts = { 0, 0 };
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return (time_t)-1;
    if (tloc) *tloc = ts.tv_sec;
    return ts.tv_sec;
}

int gettimeofday(struct timeval* tv, void* tz) {
    (void)tz;
    if (!tv) { errno = EFAULT; return -1; }
    struct timespec ts = { 0, 0 };
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return -1;
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = (suseconds_t)(ts.tv_nsec / 1000L);
    return 0;
}

struct tm* gmtime_r(const time_t* timep, struct tm* result) {
    if (!timep || !result) { errno = EINVAL; return NULL; }
    return silt_decompose_time((int64_t)*timep, 0L, "UTC", result);
}

struct tm* gmtime(const time_t* timep) {
    return gmtime_r(timep, &g_gmtime_buf);
}

struct tm* localtime_r(const time_t* timep, struct tm* result) {
    if (!timep || !result) { errno = EINVAL; return NULL; }
    tzset();
    return silt_decompose_time((int64_t)*timep, g_tz.utcoff, g_tz.std_name, result);
}

struct tm* localtime(const time_t* timep) {
    return localtime_r(timep, &g_localtime_buf);
}

time_t timegm(struct tm* tm_ptr) {
    if (!tm_ptr) { errno = EINVAL; return (time_t)-1; }
    return silt_normalize_tm(tm_ptr, 0L, "UTC");
}

time_t mktime(struct tm* tm_ptr) {
    if (!tm_ptr) { errno = EINVAL; return (time_t)-1; }
    tzset();
    return silt_normalize_tm(tm_ptr, g_tz.utcoff, g_tz.std_name);
}

size_t strftime(char* s, size_t max, const char* format, const struct tm* tm_ptr) {
    return silt_strftime_impl(s, max, format, tm_ptr);
}

char* ctime(const time_t* timep) {
    static char buf[32];
    static const char* const wdays[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    struct tm tm_val;
    if (!timep || !localtime_r(timep, &tm_val)) return NULL;
    int w = (tm_val.tm_wday >= 0 && tm_val.tm_wday < 7) ? tm_val.tm_wday : 0;
    int m = (tm_val.tm_mon >= 0 && tm_val.tm_mon < 12) ? tm_val.tm_mon : 0;
    snprintf(buf, sizeof(buf), "%s %s %2d %02d:%02d:%02d %d\n",
             wdays[w], months[m], tm_val.tm_mday,
             tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec, tm_val.tm_year + 1900);
    return buf;
}

clock_t times(struct tms* buf) {
    if (buf) {
        buf->tms_utime = 0;
        buf->tms_stime = 0;
        buf->tms_cutime = 0;
        buf->tms_cstime = 0;
    }
    return (clock_t)0;
}
