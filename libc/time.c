#include "libneva.h"
#include "system.h"

#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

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

static uint64_t silt_monotonic_ns(void) {
    NevaStartupHandleV1 record;
    if (neva_startup_find("system", &record) != NEVA_STATUS_OK) return 0;
    uint64_t freq = sys_rpc(record.handle, SYSTEM_RPC_COUNTER_FREQUENCY, 0, 0);
    uint64_t ticks = sys_rpc(record.handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    if (freq != 0 && ticks != (uint64_t)-1 && freq != (uint64_t)-1) {
        uint64_t sec = ticks / freq;
        uint64_t rem = ticks % freq;
        uint64_t nsec = mul_div_u64(rem, 1000000000ULL, freq);
        if (sec > UINT64_MAX / 1000000000ULL) return UINT64_MAX;
        uint64_t base = sec * 1000000000ULL;
        return base > UINT64_MAX - nsec ? UINT64_MAX : base + nsec;
    }
    uint64_t uptime_ms = sys_rpc(record.handle, SYSTEM_RPC_UPTIME, 0, 0);
    if (uptime_ms == (uint64_t)-1) return 0;
    return uptime_ms > UINT64_MAX / 1000000ULL ? UINT64_MAX : uptime_ms * 1000000ULL;
}

int clock_gettime(clockid_t clock_id, struct timespec* ts) {
    if (!ts) { errno = EFAULT; return -1; }
    if (clock_id != CLOCK_MONOTONIC && clock_id != CLOCK_REALTIME) {
        errno = EINVAL;
        return -1;
    }
    uint64_t ns = silt_monotonic_ns();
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

    while (now < target) {
        uint64_t remaining_ns = target - now;
        uint64_t rem_ms = (remaining_ns + 999999ULL) / 1000000ULL;
        uint64_t slice = rem_ms > 25ULL ? 25ULL : rem_ms;
        if (slice == 0) slice = 1;
        sys_sleep(slice);
        now = silt_monotonic_ns();
        if (sys_signal_epoch() != epoch) {
            if (rem) {
                uint64_t left = target > now ? target - now : 0;
                rem->tv_sec = (time_t)(left / 1000000000ULL);
                rem->tv_nsec = (long)(left % 1000000000ULL);
            }
            errno = EINTR;
            return -1;
        }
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
