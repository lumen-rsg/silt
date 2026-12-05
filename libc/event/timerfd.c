#include "../fd/fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define SILT_TIMERFD_MAX 16U

typedef struct {
    int active;
    int clockid;
    uint64_t next_ns;
    uint64_t interval_ns;
} SiltTimerSlot;

static SiltTimerSlot g_timers[SILT_TIMERFD_MAX];

static uint64_t timer_now_ns(void) {
    NevaStartupHandleV1 sys;
    if (neva_startup_find("system", &sys) != NEVA_STATUS_OK) return 0;
    return sys_rpc(sys.handle, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static int timespec_to_ns(const struct timespec* ts, uint64_t* out) {
    if (!ts || ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) {
        return -1;
    }
    uint64_t sec = (uint64_t)ts->tv_sec;
    if (sec > (UINT64_MAX - (uint64_t)ts->tv_nsec) / 1000000000ULL) {
        return -1;
    }
    *out = sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
    return 0;
}

static void ns_to_timespec(uint64_t ns, struct timespec* out) {
    out->tv_sec = (time_t)(ns / 1000000000ULL);
    out->tv_nsec = (long)(ns % 1000000000ULL);
}

int timerfd_create(int clockid, int flags) {
    if (clockid != CLOCK_MONOTONIC && clockid != CLOCK_REALTIME) {
        errno = EINVAL;
        return -1;
    }
    if ((flags & ~(TFD_CLOEXEC | TFD_NONBLOCK)) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (silt_fd_capacity(1) < 0) return -1;

    int slot = -1;
    for (uint32_t i = 0; i < SILT_TIMERFD_MAX; i++) {
        if (!g_timers[i].active) {
            g_timers[i] = (SiltTimerSlot){ .active = 1, .clockid = clockid };
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) { errno = EMFILE; return -1; }

    int st_flags = O_RDONLY | ((flags & TFD_NONBLOCK) ? O_NONBLOCK : 0);
    int desc = silt_fd_description_alloc(
        SILT_DESCRIPTION_TIMERFD, (uint32_t)(slot + 1), 0, st_flags, NULL);
    if (desc < 0) {
        g_timers[slot] = (SiltTimerSlot){ 0 };
        return -1;
    }
    int fd = silt_fd_alloc_from(
        desc, 0, (flags & TFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    return fd;
}

void silt_timerfd_release(uint32_t handle) {
    if (handle >= 1U && handle <= SILT_TIMERFD_MAX) {
        g_timers[handle - 1U] = (SiltTimerSlot){ 0 };
    }
}

int timerfd_settime(int fd, int flags, const struct itimerspec* new_value,
                    struct itimerspec* old_value) {
    if ((flags & ~TFD_TIMER_ABSTIME) != 0) { errno = EINVAL; return -1; }
    if (!new_value) { errno = EFAULT; return -1; }
    SiltOpenDescription* desc = silt_fd_get(fd);
    if (!desc) return -1;
    if (desc->kind != SILT_DESCRIPTION_TIMERFD || desc->handle == 0
        || desc->handle > SILT_TIMERFD_MAX) {
        errno = EINVAL;
        return -1;
    }

    uint64_t val_ns = 0, int_ns = 0;
    if (timespec_to_ns(&new_value->it_value, &val_ns) < 0
        || timespec_to_ns(&new_value->it_interval, &int_ns) < 0) {
        errno = EINVAL;
        return -1;
    }

    if (old_value && timerfd_gettime(fd, old_value) < 0) return -1;

    SiltTimerSlot* slot = &g_timers[desc->handle - 1U];
    if (val_ns == 0) {
        slot->next_ns = 0;
        slot->interval_ns = 0;
        return 0;
    }
    uint64_t now = timer_now_ns();
    slot->next_ns = (flags & TFD_TIMER_ABSTIME) ? val_ns : (now + val_ns);
    slot->interval_ns = int_ns;
    return 0;
}

int timerfd_gettime(int fd, struct itimerspec* curr_value) {
    if (!curr_value) { errno = EFAULT; return -1; }
    SiltOpenDescription* desc = silt_fd_get(fd);
    if (!desc) return -1;
    if (desc->kind != SILT_DESCRIPTION_TIMERFD || desc->handle == 0
        || desc->handle > SILT_TIMERFD_MAX) {
        errno = EINVAL;
        return -1;
    }
    SiltTimerSlot* slot = &g_timers[desc->handle - 1U];
    uint64_t now = timer_now_ns();
    uint64_t rem = (slot->next_ns > now) ? (slot->next_ns - now) : 0;
    ns_to_timespec(rem, &curr_value->it_value);
    ns_to_timespec(slot->interval_ns, &curr_value->it_interval);
    return 0;
}

uint64_t silt_timerfd_next_deadline_ns(int fd) {
    if (fd < 0 || fd >= SILT_DESCRIPTOR_MAX
        || g_silt_descriptors[fd].description == 0) {
        return UINT64_MAX;
    }
    SiltOpenDescription* desc =
        &g_silt_descriptions[g_silt_descriptors[fd].description - 1U];
    if (desc->kind != SILT_DESCRIPTION_TIMERFD || desc->handle == 0
        || desc->handle > SILT_TIMERFD_MAX) {
        return UINT64_MAX;
    }
    uint64_t next = g_timers[desc->handle - 1U].next_ns;
    return next == 0 ? UINT64_MAX : next;
}

int silt_timerfd_poll_ready(SiltOpenDescription* desc, short events,
                            short* revents_out, int* waitable_out) {
    *revents_out = 0;
    *waitable_out = 0;
    if (!desc || desc->handle == 0 || desc->handle > SILT_TIMERFD_MAX) {
        *revents_out = POLLERR;
        return 0;
    }
    SiltTimerSlot* slot = &g_timers[desc->handle - 1U];
    if (slot->next_ns != 0 && timer_now_ns() >= slot->next_ns) {
        *revents_out = (short)(events & (POLLIN | POLLRDNORM));
    } else if (slot->next_ns != 0) {
        *waitable_out = 1;
    }
    return 0;
}

ssize_t silt_timerfd_read(SiltOpenDescription* desc, void* buf, size_t size) {
    if (size < sizeof(uint64_t)) { errno = EINVAL; return -1; }
    if (!buf) { errno = EFAULT; return -1; }
    if (!desc || desc->handle == 0 || desc->handle > SILT_TIMERFD_MAX) {
        errno = EBADF;
        return -1;
    }
    SiltTimerSlot* slot = &g_timers[desc->handle - 1U];
    if (slot->next_ns == 0) {
        errno = EAGAIN;
        return -1;
    }

    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        uint64_t now = timer_now_ns();
        if (now >= slot->next_ns) {
            uint64_t expirations = 1U;
            if (slot->interval_ns > 0) {
                uint64_t elapsed = now - slot->next_ns;
                uint64_t extra = elapsed / slot->interval_ns;
                expirations += extra;
                slot->next_ns += (extra + 1U) * slot->interval_ns;
            } else {
                slot->next_ns = 0;
            }
            memcpy(buf, &expirations, sizeof(expirations));
            return (ssize_t)sizeof(expirations);
        }
        if (desc->status_flags & O_NONBLOCK) {
            errno = EAGAIN;
            return -1;
        }
        uint64_t rem_ns = slot->next_ns - now;
        uint64_t rem_ms = (rem_ns + 999999ULL) / 1000000ULL;
        if (rem_ms > 5) rem_ms = 5;
        if (rem_ms == 0) rem_ms = 1;
        (void)sys_sleep(rem_ms);
        if (sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }
    }
}
