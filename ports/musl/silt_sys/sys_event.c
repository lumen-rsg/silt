#include "silt_sys_internal.h"

#include <string.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/timerfd.h>

#define SILT_EPOLL_MAX 64U
#define SILT_TIMER_MAX 64U
#define SILT_SFD_MAX   16U

typedef struct {
    int in_use;
    int fd;
    int desc_idx;
    uint32_t events;
    epoll_data_t data;
} SiltEpollEntry;

typedef struct {
    int active;
    SiltEpollEntry entries[SILT_SYS_FD_MAX];
} SiltEpollInst;

typedef struct {
    int active;
    uint64_t deadline_ns;
    uint64_t interval_ns;
    int armed;
    int clockid;
} SiltTimerInst;

typedef struct {
    int active;
    uint64_t mask_bits;
    uint32_t event_handle;
} SiltSfdInst;

static SiltEpollInst g_epolls[SILT_EPOLL_MAX];
static SiltTimerInst g_timers[SILT_TIMER_MAX];
static SiltSfdInst g_sfds[SILT_SFD_MAX];
static volatile uint64_t g_sfd_pending;
static SiltSysLock g_event_lock;

void silt_sys_event_reset_locks_in_child(void) {
    silt_sys_lock_reset(&g_event_lock);
}

static void sfd_signal_catcher(int neva_sig) {
    int sig = silt_neva_to_linux_sig(neva_sig);
    if (sig <= 0 || sig >= 64) return;
    uint64_t bit = 1ULL << (unsigned int)(sig - 1);
    g_sfd_pending |= bit;
    for (uint32_t i = 0; i < SILT_SFD_MAX; i++) {
        if (g_sfds[i].active && (g_sfds[i].mask_bits & bit) != 0
            && g_sfds[i].event_handle) {
            (void)sys_event_signal(g_sfds[i].event_handle, 1);
        }
    }
}

uint64_t silt_sys_signalfd_watched_mask(void) {
    uint64_t m = 0;
    for (uint32_t i = 0; i < SILT_SFD_MAX; i++) {
        if (g_sfds[i].active) m |= g_sfds[i].mask_bits;
    }
    return m;
}

void silt_sys_epoll_release(uint32_t handle) {
    if (handle >= 1U && handle <= SILT_EPOLL_MAX) {
        silt_sys_lock(&g_event_lock);
        g_epolls[handle - 1U] = (SiltEpollInst){ 0 };
        silt_sys_unlock(&g_event_lock);
    }
}

void silt_sys_epoll_notify_fd_closed(int fd, int desc_idx) {
    if (fd < 0) return;
    silt_sys_lock(&g_event_lock);
    for (uint32_t e = 0; e < SILT_EPOLL_MAX; e++) {
        if (!g_epolls[e].active) continue;
        for (int i = 0; i < SILT_SYS_FD_MAX; i++) {
            SiltEpollEntry* ent = &g_epolls[e].entries[i];
            if (ent->in_use && ent->fd == fd
                && (desc_idx < 0 || ent->desc_idx == desc_idx)) {
                *ent = (SiltEpollEntry){ 0 };
            }
        }
    }
    silt_sys_unlock(&g_event_lock);
}

void silt_sys_timerfd_release(uint32_t handle) {
    if (handle >= 1U && handle <= SILT_TIMER_MAX) {
        silt_sys_lock(&g_event_lock);
        g_timers[handle - 1U] = (SiltTimerInst){ 0 };
        silt_sys_unlock(&g_event_lock);
    }
}

void silt_sys_signalfd_release(uint32_t handle) {
    if (handle >= 1U && handle <= SILT_SFD_MAX) {
        silt_sys_lock(&g_event_lock);
        uint32_t ev = g_sfds[handle - 1U].event_handle;
        g_sfds[handle - 1U] = (SiltSfdInst){ 0 };
        silt_sys_unlock(&g_event_lock);
        if (ev) (void)sys_handle_close(ev);
        sigset_t empty = { 0 };
        (void)silt_sys_rt_sigprocmask(0 /* SIG_BLOCK */, &empty, NULL,
                                      sizeof(uint64_t));
    }
}

static uint64_t eventfd_read_u64_le(const uint8_t b[8]) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)b[i]) << (i * 8);
    return v;
}

static void eventfd_write_u64_le(uint8_t b[8], uint64_t v) {
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (i * 8));
}

static int wait_eventfd_change(uint32_t handle, int writing, uint64_t epoch) {
    int64_t ev = (int64_t)sys_rpc(
        handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
    if (ev <= 0 || ev > UINT32_MAX) {
        sys_sleep(1);
        return (sys_signal_epoch() != epoch) ? -EINTR : 0;
    }
    uint32_t ready_bit = writing ? NEVA_BYTE_STREAM_WRITABLE : NEVA_BYTE_STREAM_READABLE;
    int64_t q = (int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    if (q < 0 || ((uint64_t)q & (ready_bit | NEVA_BYTE_STREAM_PEER_CLOSED)) != 0) {
        (void)sys_handle_close((uint32_t)ev);
        return (sys_signal_epoch() != epoch) ? -EINTR : 0;
    }
    NevaStatus st = sys_event_wait_epoch(
        (uint32_t)ev, NEVA_DEADLINE_INFINITE, epoch);
    (void)sys_handle_close((uint32_t)ev);
    if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
        return -EINTR;
    }
    return 0;
}

long silt_sys_eventfd2(unsigned int initval, int flags) {
    if ((flags & ~(EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE)) != 0) return -EINVAL;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
    uint32_t reader = 0, writer = 0;
    if (sys_byte_stream_create(&reader, &writer) != NEVA_STATUS_OK
        || !reader || !writer) {
        return -ENOMEM;
    }
    if (initval > 0) {
        uint8_t buf[8];
        eventfd_write_u64_le(buf, (uint64_t)initval);
        if ((int64_t)sys_rpc(writer, BYTE_STREAM_RPC_WRITE,
                             (uint64_t)(uintptr_t)buf, 8) != 8) {
            (void)sys_handle_close(reader);
            (void)sys_handle_close(writer);
            return -ENOMEM;
        }
    }
    int status_flags = O_RDWR | ((flags & EFD_NONBLOCK) ? O_NONBLOCK : 0);
    int d = silt_sys_desc_alloc(
        SILT_SYS_EVENTFD, reader,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER,
        status_flags, NULL);
    if (d < 0) {
        (void)sys_handle_close(reader);
        (void)sys_handle_close(writer);
        return d;
    }
    g_silt_sys_descs[d].aux_handle = writer;
    g_silt_sys_descs[d].aux_value = (uint64_t)(flags & EFD_SEMAPHORE);
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & EFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

long silt_sys_eventfd_io(SiltSysDesc* d, void* buf, size_t len, int writing) {
    if (!d || d->kind != SILT_SYS_EVENTFD) return -EBADF;
    if (len < sizeof(uint64_t)) return -EINVAL;
    if (!buf) return -EFAULT;
    uint64_t epoch = sys_signal_epoch();
    if (writing) {
        uint64_t val = eventfd_read_u64_le((const uint8_t*)buf);
        if (val == UINT64_MAX) return -EINVAL;
        if (val == 0) return sizeof(uint64_t);
        uint8_t chunk[8];
        eventfd_write_u64_le(chunk, val);
        for (;;) {
            int64_t rc = (int64_t)sys_rpc(
                d->aux_handle, BYTE_STREAM_RPC_WRITE,
                (uint64_t)(uintptr_t)chunk, 8);
            if (rc == 8) return sizeof(uint64_t);
            if (rc != NEVA_STATUS_WOULD_BLOCK) return -EIO;
            if (d->status_flags & O_NONBLOCK) return -EAGAIN;
            int wrc = wait_eventfd_change(d->aux_handle, 1, epoch);
            if (wrc < 0) return wrc;
        }
    }
    for (;;) {
        uint64_t total = 0;
        uint8_t chunk[8];
        int64_t got = (int64_t)sys_rpc(
            d->handle, BYTE_STREAM_RPC_READ, (uint64_t)(uintptr_t)chunk, 8);
        if (got == 8) {
            uint64_t val = eventfd_read_u64_le(chunk);
            if ((d->aux_value & EFD_SEMAPHORE) != 0) {
                if (val > 1U) {
                    eventfd_write_u64_le(chunk, val - 1U);
                    (void)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_WRITE,
                                  (uint64_t)(uintptr_t)chunk, 8);
                }
                total = 1U;
            } else {
                total = val;
                while ((int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_READ,
                                        (uint64_t)(uintptr_t)chunk, 8) == 8) {
                    uint64_t more = eventfd_read_u64_le(chunk);
                    if (total > UINT64_MAX - 1U - more) total = UINT64_MAX - 1U;
                    else total += more;
                }
            }
            eventfd_write_u64_le((uint8_t*)buf, total);
            return sizeof(uint64_t);
        }
        if (got != NEVA_STATUS_WOULD_BLOCK) return -EIO;
        if (d->status_flags & O_NONBLOCK) return -EAGAIN;
        int wrc = wait_eventfd_change(d->handle, 0, epoch);
        if (wrc < 0) return wrc;
    }
}

static uint64_t ts_to_ns(const struct timespec* ts) {
    return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

static uint64_t timerfd_now_ns(int clockid) {
    if (clockid == CLOCK_REALTIME) {
        struct timespec ts = { 0 };
        if (silt_sys_clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            return ts_to_ns(&ts);
        }
    }
    return silt_sys_now_ns();
}

long silt_sys_timerfd_create(int clockid, int flags) {
    if (clockid != CLOCK_MONOTONIC && clockid != CLOCK_REALTIME
        && clockid != CLOCK_BOOTTIME) {
        return -EINVAL;
    }
    if ((flags & ~(TFD_CLOEXEC | TFD_NONBLOCK)) != 0) return -EINVAL;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
    silt_sys_lock(&g_event_lock);
    int slot = -1;
    for (uint32_t i = 0; i < SILT_TIMER_MAX; i++) {
        if (!g_timers[i].active) {
            g_timers[i] = (SiltTimerInst){
                .active = 1,
                .clockid = (clockid == CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC),
            };
            slot = (int)i;
            break;
        }
    }
    silt_sys_unlock(&g_event_lock);
    if (slot < 0) return -EMFILE;
    int d = silt_sys_desc_alloc(
        SILT_SYS_TIMERFD, (uint32_t)(slot + 1), 0,
        O_RDONLY | ((flags & TFD_NONBLOCK) ? O_NONBLOCK : 0), NULL);
    if (d < 0) {
        silt_sys_lock(&g_event_lock);
        g_timers[slot] = (SiltTimerInst){ 0 };
        silt_sys_unlock(&g_event_lock);
        return d;
    }
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & TFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    return fd;
}

long silt_sys_timerfd_settime(int fd, int flags, const struct itimerspec* new_v,
                              struct itimerspec* old_v) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_TIMERFD || d->handle == 0 || d->handle > SILT_TIMER_MAX) {
        return -EINVAL;
    }
    if (!new_v) return -EFAULT;
    if (old_v) (void)silt_sys_timerfd_gettime(fd, old_v);
    uint64_t val = ts_to_ns(&new_v->it_value);
    uint64_t interval = ts_to_ns(&new_v->it_interval);
    silt_sys_lock(&g_event_lock);
    int clk = g_timers[d->handle - 1U].clockid;
    silt_sys_unlock(&g_event_lock);
    uint64_t now = timerfd_now_ns(clk);
    uint64_t deadline = (val == 0) ? 0
        : ((flags & TFD_TIMER_ABSTIME) ? val : now + val);
    silt_sys_lock(&g_event_lock);
    SiltTimerInst* t = &g_timers[d->handle - 1U];
    t->interval_ns = interval;
    t->armed = (val != 0);
    t->deadline_ns = deadline;
    silt_sys_unlock(&g_event_lock);
    return 0;
}

long silt_sys_timerfd_gettime(int fd, struct itimerspec* curr_v) {
    if (!curr_v) return -EFAULT;
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_TIMERFD || d->handle == 0 || d->handle > SILT_TIMER_MAX) {
        return -EINVAL;
    }
    silt_sys_lock(&g_event_lock);
    SiltTimerInst snap = g_timers[d->handle - 1U];
    silt_sys_unlock(&g_event_lock);
    memset(curr_v, 0, sizeof(*curr_v));
    if (snap.armed) {
        uint64_t now = timerfd_now_ns(snap.clockid);
        uint64_t rem = snap.deadline_ns > now ? snap.deadline_ns - now : 1ULL;
        curr_v->it_value.tv_sec = (time_t)(rem / 1000000000ULL);
        curr_v->it_value.tv_nsec = (long)(rem % 1000000000ULL);
    }
    curr_v->it_interval.tv_sec = (time_t)(snap.interval_ns / 1000000000ULL);
    curr_v->it_interval.tv_nsec = (long)(snap.interval_ns % 1000000000ULL);
    return 0;
}

long silt_sys_timerfd_read(SiltSysDesc* d, void* buf, size_t len) {
    if (!d || d->kind != SILT_SYS_TIMERFD || d->handle == 0 || d->handle > SILT_TIMER_MAX) {
        return -EINVAL;
    }
    if (len < sizeof(uint64_t)) return -EINVAL;
    silt_sys_lock(&g_event_lock);
    SiltTimerInst* t = &g_timers[d->handle - 1U];
    if (!t->armed) {
        silt_sys_unlock(&g_event_lock);
        return -EAGAIN;
    }
    uint64_t deadline = t->deadline_ns;
    int clk = t->clockid;
    silt_sys_unlock(&g_event_lock);

    uint64_t now = timerfd_now_ns(clk);
    if (now < deadline) {
        if (d->status_flags & O_NONBLOCK) return -EAGAIN;
        uint64_t wait_ms = (deadline - now + 999999ULL) / 1000000ULL;
        sys_sleep((uint32_t)(wait_ms > UINT32_MAX ? UINT32_MAX : wait_ms));
        now = timerfd_now_ns(clk);
    }
    uint64_t exp = 1;
    silt_sys_lock(&g_event_lock);
    t = &g_timers[d->handle - 1U];
    if (!t->armed) {
        silt_sys_unlock(&g_event_lock);
        return -EAGAIN;
    }
    if (t->interval_ns > 0) {
        if (now > t->deadline_ns) exp += (now - t->deadline_ns) / t->interval_ns;
        t->deadline_ns += exp * t->interval_ns;
    } else {
        t->armed = 0;
        t->deadline_ns = 0;
    }
    silt_sys_unlock(&g_event_lock);
    memcpy(buf, &exp, sizeof(exp));
    return sizeof(uint64_t);
}

long silt_sys_signalfd4(int fd, const sigset_t* mask, size_t sigsetsize,
                        int flags) {
    if (!mask) return -EFAULT;
    if (sigsetsize != sizeof(uint64_t)) return -EINVAL;
    if ((flags & ~(SFD_NONBLOCK | SFD_CLOEXEC)) != 0) return -EINVAL;

    uint64_t m = 0;
    memcpy(&m, mask, sizeof(m));
    m &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

    uint32_t ev_handle = 0;
    int ret_fd = fd;
    if (fd == -1) {
        if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
        int64_t ev_res = sys_event_create(0, UINT64_MAX);
        if (ev_res <= 0) return -ENOMEM;
        uint32_t ev = (uint32_t)ev_res;
        silt_sys_lock(&g_event_lock);
        int slot = -1;
        for (uint32_t i = 0; i < SILT_SFD_MAX; i++) {
            if (!g_sfds[i].active) { slot = (int)i; break; }
        }
        if (slot < 0) {
            silt_sys_unlock(&g_event_lock);
            (void)sys_handle_close(ev);
            return -EMFILE;
        }
        g_sfds[slot] = (SiltSfdInst){
            .active = 1, .mask_bits = m, .event_handle = ev,
        };
        silt_sys_unlock(&g_event_lock);
        int d = silt_sys_desc_alloc(
            SILT_SYS_SIGNALFD, (uint32_t)(slot + 1), 0,
            O_RDONLY | ((flags & SFD_NONBLOCK) ? O_NONBLOCK : 0), NULL);
        if (d < 0) {
            silt_sys_lock(&g_event_lock);
            g_sfds[slot] = (SiltSfdInst){ 0 };
            silt_sys_unlock(&g_event_lock);
            (void)sys_handle_close(ev);
            return d;
        }
        ret_fd = silt_sys_fd_alloc_from(d, 0, (flags & SFD_CLOEXEC) ? FD_CLOEXEC : 0);
        if (ret_fd < 0) { silt_sys_desc_release(d); return ret_fd; }
        ev_handle = ev;
    } else {
        SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
        if (!d) return -EBADF;
        if (d->kind != SILT_SYS_SIGNALFD || d->handle == 0 || d->handle > SILT_SFD_MAX) {
            return -EINVAL;
        }
        silt_sys_lock(&g_event_lock);
        g_sfds[d->handle - 1U].mask_bits = m;
        ev_handle = g_sfds[d->handle - 1U].event_handle;
        silt_sys_unlock(&g_event_lock);
    }

    for (int sig = 1; sig < 32; sig++) {
        if ((m & (1ULL << (unsigned int)(sig - 1))) != 0) {
            (void)sys_signal_action(
                silt_linux_to_neva_sig(sig),
                (sighandler_t)(uintptr_t)sfd_signal_catcher, 0, 1, NULL);
        }
    }
    if ((g_sfd_pending & m) != 0 && ev_handle) {
        (void)sys_event_signal(ev_handle, 1);
    }
    sigset_t empty = { 0 };
    (void)silt_sys_rt_sigprocmask(0 /* SIG_BLOCK */, &empty, NULL,
                                  sizeof(sigset_t));
    return ret_fd;
}

long silt_sys_signalfd_read(SiltSysDesc* d, void* buf, size_t len) {
    if (!d || d->kind != SILT_SYS_SIGNALFD || d->handle == 0 || d->handle > SILT_SFD_MAX) {
        return -EINVAL;
    }
    if (len < sizeof(struct signalfd_siginfo)) return -EINVAL;
    silt_sys_lock(&g_event_lock);
    uint64_t mask_bits = g_sfds[d->handle - 1U].mask_bits;
    uint32_t ev_handle = g_sfds[d->handle - 1U].event_handle;
    silt_sys_unlock(&g_event_lock);

    uint64_t avail = g_sfd_pending & mask_bits;
    if (avail == 0) {
        if (d->status_flags & O_NONBLOCK) return -EAGAIN;
        while ((g_sfd_pending & mask_bits) == 0) {
            if (ev_handle) {
                (void)sys_event_wait(ev_handle, NEVA_DEADLINE_INFINITE, 0);
            } else {
                sys_sleep(5);
            }
        }
        avail = g_sfd_pending & mask_bits;
    }

    int sig = 1;
    while (sig < 32 && (avail & (1ULL << (unsigned int)(sig - 1))) == 0) sig++;
    if (sig >= 32) return -EAGAIN;

    g_sfd_pending &= ~(1ULL << (unsigned int)(sig - 1));
    if ((g_sfd_pending & mask_bits) == 0 && ev_handle) {
        while (sys_event_wait(ev_handle, 0, EVENT_WAIT_NONBLOCK) == NEVA_STATUS_OK) {}
    }

    struct signalfd_siginfo si;
    memset(&si, 0, sizeof(si));
    si.ssi_signo = (uint32_t)sig;
    memcpy(buf, &si, sizeof(si));
    return sizeof(si);
}

static size_t snapshot_epoll_children(uint32_t ep_handle,
                                      struct pollfd out[SILT_SYS_FD_MAX]) {
    size_t n = 0;
    if (ep_handle == 0 || ep_handle > SILT_EPOLL_MAX) return 0;
    silt_sys_lock(&g_event_lock);
    SiltEpollInst* inst = &g_epolls[ep_handle - 1U];
    if (inst->active) {
        for (int i = 0; i < SILT_SYS_FD_MAX; i++) {
            if (!inst->entries[i].in_use || inst->entries[i].events == 0) continue;
            short pev = 0;
            if (inst->entries[i].events & EPOLLIN) pev |= POLLIN;
            if (inst->entries[i].events & EPOLLOUT) pev |= POLLOUT;
            if (inst->entries[i].events & EPOLLPRI) pev |= POLLPRI;
            if (pev != 0) {
                out[n++] = (struct pollfd){ .fd = inst->entries[i].fd, .events = pev };
            }
        }
    }
    silt_sys_unlock(&g_event_lock);
    return n;
}

static int desc_poll_ready_depth(int fd, short events, short* revents_out,
                                 int* waitable_out, int depth) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) {
        if (revents_out) *revents_out = POLLNVAL;
        if (waitable_out) *waitable_out = 0;
        return -EBADF;
    }
    short rev = 0;
    int waitable = 0;
    switch (d->kind) {
        case SILT_SYS_NULL:
        case SILT_SYS_ZERO:
        case SILT_SYS_URANDOM:
        case SILT_SYS_FILE:
        case SILT_SYS_SHM:
            rev = (short)(events & (POLLIN | POLLOUT));
            break;
        case SILT_SYS_TTY:
        case SILT_SYS_PTY_SLAVE: {
            NevaServiceResult res = sys_service_call(
                d->handle, PTY_SLAVE_RPC_QUERY, NEVA_TTY_QUERY_READINESS,
                0, 0, 0, NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value < 0) rev |= POLLERR;
            else {
                if ((events & POLLIN) && (res.value & NEVA_TTY_READY_READABLE)) rev |= POLLIN;
                if ((events & POLLOUT) && (res.value & NEVA_TTY_READY_WRITABLE)) rev |= POLLOUT;
                if (res.value & NEVA_TTY_READY_HUNG_UP) rev |= POLLHUP;
            }
            waitable = 1;
            break;
        }
        case SILT_SYS_PTY_MASTER: {
            NevaServiceResult res = sys_service_call(
                d->handle, PTY_MASTER_RPC_QUERY, NEVA_TTY_QUERY_READINESS,
                0, 0, 0, NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value < 0) rev |= POLLERR;
            else {
                if ((events & POLLIN) && (res.value & NEVA_TTY_READY_READABLE)) rev |= POLLIN;
                if ((events & POLLOUT) && (res.value & NEVA_TTY_READY_WRITABLE)) rev |= POLLOUT;
                if (res.value & NEVA_TTY_READY_HUNG_UP) rev |= POLLHUP;
            }
            waitable = 1;
            break;
        }
        case SILT_SYS_PIPE_READ:
        case SILT_SYS_PIPE_WRITE: {
            int64_t r = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
            if (r < 0) {
                rev |= POLLERR;
            } else {
                if ((events & POLLIN) && (r & NEVA_BYTE_STREAM_READABLE)) rev |= POLLIN;
                if ((events & POLLOUT) && (r & NEVA_BYTE_STREAM_WRITABLE)) rev |= POLLOUT;
                if (r & NEVA_BYTE_STREAM_PEER_CLOSED) {
                    rev |= (d->kind == SILT_SYS_PIPE_WRITE) ? POLLERR : POLLHUP;
                }
            }
            waitable = 1;
            break;
        }
        case SILT_SYS_SOCKETPAIR: {
            if (events & POLLIN) {
                if (!d->handle) {
                    rev |= POLLHUP;
                } else {
                    int64_t r = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
                    if (r < 0) rev |= POLLERR;
                    else {
                        if (r & NEVA_BYTE_STREAM_READABLE) rev |= POLLIN;
                        if (r & NEVA_BYTE_STREAM_PEER_CLOSED) rev |= POLLHUP;
                    }
                }
            }
            if (events & POLLOUT) {
                if (!d->aux_handle) {
                    rev |= POLLERR;
                } else {
                    int64_t w = (int64_t)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_QUERY, 0, 0);
                    if (w < 0) rev |= POLLERR;
                    else if (w & NEVA_BYTE_STREAM_PEER_CLOSED) rev |= POLLERR;
                    else if (w & NEVA_BYTE_STREAM_WRITABLE) rev |= POLLOUT;
                }
            }
            waitable = 1;
            break;
        }
        case SILT_SYS_SOCKET:
            (void)silt_sys_socket_poll_ready((int)d->handle, events, &rev, &waitable);
            break;
        case SILT_SYS_UNIX_LISTEN:
            (void)silt_sys_unix_listen_poll_ready(d, events, &rev, &waitable);
            break;
        case SILT_SYS_EVENTFD: {
            int64_t rq = d->handle
                ? (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0) : -1;
            int64_t wq = d->aux_handle
                ? (int64_t)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_QUERY, 0, 0) : -1;
            if (rq >= 0 && ((uint64_t)rq & NEVA_BYTE_STREAM_READABLE) != 0) {
                rev |= (short)(events & (POLLIN | POLLRDNORM));
            }
            if (wq >= 0 && ((uint64_t)wq & NEVA_BYTE_STREAM_WRITABLE) != 0) {
                rev |= (short)(events & (POLLOUT | POLLWRNORM));
            }
            waitable = 1;
            break;
        }
        case SILT_SYS_TIMERFD:
            if (d->handle >= 1U && d->handle <= SILT_TIMER_MAX) {
                silt_sys_lock(&g_event_lock);
                SiltTimerInst snap = g_timers[d->handle - 1U];
                silt_sys_unlock(&g_event_lock);
                if ((events & POLLIN) && snap.armed
                    && timerfd_now_ns(snap.clockid) >= snap.deadline_ns) {
                    rev |= POLLIN;
                }
            }
            waitable = 1;
            break;
        case SILT_SYS_SIGNALFD:
            if (d->handle >= 1U && d->handle <= SILT_SFD_MAX) {
                if ((events & POLLIN)
                    && (g_sfd_pending & g_sfds[d->handle - 1U].mask_bits) != 0) {
                    rev |= POLLIN;
                }
            }
            waitable = 1;
            break;
        case SILT_SYS_SND_DSP:
        case SILT_SYS_SND_MIXER:
        case SILT_SYS_SND_STAT:
            (void)silt_sys_snd_poll_ready(d, events, &rev, &waitable);
            break;
        case SILT_SYS_EPOLL:
            if (depth < 2 && d->handle >= 1U && d->handle <= SILT_EPOLL_MAX
                && (events & (POLLIN | POLLRDNORM)) != 0) {
                struct pollfd children[SILT_SYS_FD_MAX];
                size_t n = snapshot_epoll_children(d->handle, children);
                for (size_t i = 0; i < n; i++) {
                    short child_rev = 0;
                    if (desc_poll_ready_depth(children[i].fd, children[i].events,
                                              &child_rev, NULL, depth + 1) == 0
                        && (child_rev & (POLLIN | POLLOUT | POLLPRI | POLLHUP | POLLERR)) != 0) {
                        rev |= (short)(events & (POLLIN | POLLRDNORM));
                        break;
                    }
                }
            }
            waitable = 1;
            break;
        default:
            rev = POLLNVAL;
            break;
    }
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = waitable;
    return 0;
}

int silt_sys_desc_poll_ready(int fd, short events, short* revents_out, int* waitable_out) {
    return desc_poll_ready_depth(fd, events, revents_out, waitable_out, 0);
}

uint32_t silt_sys_desc_dup_wait_event(int fd, short events) {
    (void)events;
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return NEVA_INVALID_HANDLE;
    if (d->kind == SILT_SYS_TTY || d->kind == SILT_SYS_PTY_SLAVE) {
        NevaServiceResult r = sys_service_call(
            d->handle, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        return r.status == NEVA_STATUS_OK ? r.handle : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_PTY_MASTER) {
        NevaServiceResult r = sys_service_call(
            d->handle, PTY_MASTER_RPC_DUP_STATE_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        return r.status == NEVA_STATUS_OK ? r.handle : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_PIPE_READ || d->kind == SILT_SYS_PIPE_WRITE) {
        int64_t ev = (int64_t)sys_rpc(
            d->handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        return (ev > 0 && ev <= UINT32_MAX) ? (uint32_t)ev : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_SOCKETPAIR) {
        uint32_t h = ((events & POLLOUT) && !(events & POLLIN) && d->aux_handle)
            ? d->aux_handle : d->handle;
        if (!h) return NEVA_INVALID_HANDLE;
        int64_t ev = (int64_t)sys_rpc(
            h, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        return (ev > 0 && ev <= UINT32_MAX) ? (uint32_t)ev : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_UNIX_LISTEN) {
        if (!d->handle) return NEVA_INVALID_HANDLE;
        int64_t ev = (int64_t)sys_rpc(
            d->handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        return (ev > 0 && ev <= UINT32_MAX) ? (uint32_t)ev : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_SOCKET) return silt_sys_socket_dup_wait_event();
    if (d->kind == SILT_SYS_EVENTFD) {
        uint32_t h = ((events & POLLOUT) && !(events & POLLIN) && d->aux_handle)
            ? d->aux_handle : d->handle;
        if (!h) return NEVA_INVALID_HANDLE;
        int64_t ev = (int64_t)sys_rpc(h, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        return (ev > 0 && ev <= UINT32_MAX) ? (uint32_t)ev : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_SIGNALFD && d->handle >= 1U && d->handle <= SILT_SFD_MAX) {
        silt_sys_lock(&g_event_lock);
        uint32_t ev = g_sfds[d->handle - 1U].event_handle;
        silt_sys_unlock(&g_event_lock);
        return ev ? sys_handle_dup(ev, HANDLE_RIGHT_READ) : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_SND_DSP) {
        return silt_sys_snd_dup_wait_event();
    }
    return NEVA_INVALID_HANDLE;
}

static void close_wait_events(const uint32_t* events, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (events[i]) (void)sys_handle_close(events[i]);
    }
}

static void collect_wait_events_depth(int fd, short events, uint32_t* out,
                                      size_t* count, size_t cap,
                                      int* has_untracked, int depth) {
    if (fd < 0) return;
    if (*count >= cap) {
        *has_untracked = 1;
        return;
    }
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return;
    if (d->kind == SILT_SYS_EPOLL) {
        if (depth >= 2 || d->handle == 0 || d->handle > SILT_EPOLL_MAX) {
            *has_untracked = 1;
            return;
        }
        struct pollfd children[SILT_SYS_FD_MAX];
        size_t n = snapshot_epoll_children(d->handle, children);
        if (n == 0) {
            *has_untracked = 1;
            return;
        }
        for (size_t i = 0; i < n; i++) {
            if (*count >= cap) {
                *has_untracked = 1;
                break;
            }
            collect_wait_events_depth(children[i].fd, children[i].events,
                                      out, count, cap, has_untracked, depth + 1);
        }
        return;
    }
    if (d->kind == SILT_SYS_TIMERFD) return;
    uint32_t h = silt_sys_desc_dup_wait_event(fd, events);
    if (h) {
        out[(*count)++] = h;
    } else {
        *has_untracked = 1;
    }
}

static void collect_timerfd_deadline_depth(int fd, short events,
                                           uint64_t* effective_deadline,
                                           int depth) {
    if (fd < 0 || (events & (POLLIN | POLLRDNORM)) == 0) return;
    SiltSysDesc* td = silt_sys_fd_get(fd, NULL);
    if (!td) return;
    if (td->kind == SILT_SYS_TIMERFD
        && td->handle >= 1U && td->handle <= SILT_TIMER_MAX) {
        silt_sys_lock(&g_event_lock);
        SiltTimerInst snap = g_timers[td->handle - 1U];
        silt_sys_unlock(&g_event_lock);
        if (snap.armed && snap.deadline_ns != 0) {
            uint64_t clk_now = timerfd_now_ns(snap.clockid);
            uint64_t rem = snap.deadline_ns > clk_now ? snap.deadline_ns - clk_now : 0;
            uint64_t mono_now = silt_sys_now_ns();
            uint64_t mono_dl = (UINT64_MAX - mono_now < rem) ? UINT64_MAX : mono_now + rem;
            if (*effective_deadline == UINT64_MAX || mono_dl < *effective_deadline) {
                *effective_deadline = mono_dl;
            }
        }
    } else if (td->kind == SILT_SYS_EPOLL && depth < 2
               && td->handle >= 1U && td->handle <= SILT_EPOLL_MAX) {
        struct pollfd children[SILT_SYS_FD_MAX];
        size_t n = snapshot_epoll_children(td->handle, children);
        for (size_t i = 0; i < n; i++) {
            collect_timerfd_deadline_depth(children[i].fd, children[i].events,
                                           effective_deadline, depth + 1);
        }
    }
}

long silt_sys_ppoll(struct pollfd* fds, nfds_t nfds, const struct timespec* ts,
                    const sigset_t* sigmask, size_t sigsetsize) {
    if (nfds > 0 && !fds) return -EFAULT;
    uint64_t timeout_ns = ts ? ts_to_ns(ts) : UINT64_MAX;
    uint64_t deadline = timeout_ns == UINT64_MAX ? UINT64_MAX : silt_sys_now_ns() + timeout_ns;

    uint64_t epoch = sys_signal_epoch();
    sigset_t oldmask;
    size_t mask_bytes = sigsetsize ? sigsetsize : sizeof(uint64_t);
    if (sigmask) {
        long mrc = silt_sys_rt_sigprocmask(2 /* SIG_SETMASK */, sigmask, &oldmask, mask_bytes);
        if (mrc < 0) return mrc;
        if (sys_signal_epoch() != epoch) {
            (void)silt_sys_rt_sigprocmask(2 /* SIG_SETMASK */, &oldmask, NULL, mask_bytes);
            return -EINTR;
        }
    }

    long ret = 0;
    uint32_t idle_iters = 0;
    for (;;) {
        int ready = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            short rev = 0;
            (void)silt_sys_desc_poll_ready(fds[i].fd, fds[i].events, &rev, NULL);
            fds[i].revents = rev;
            if (rev != 0) ready++;
        }
        if (ready > 0 || timeout_ns == 0) { ret = ready; break; }
        if (sys_signal_epoch() != epoch) { ret = -EINTR; break; }

        uint64_t now = silt_sys_now_ns();
        if (deadline != UINT64_MAX && now >= deadline) { ret = 0; break; }

        uint32_t events[NEVA_EVENT_WAIT_ANY_MAX];
        size_t ev_count = 0;
        int has_untracked = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            if (fds[i].fd < 0) continue;
            if (ev_count >= NEVA_EVENT_WAIT_ANY_MAX) {
                has_untracked = 1;
                break;
            }
            collect_wait_events_depth(fds[i].fd, fds[i].events, events,
                                      &ev_count, NEVA_EVENT_WAIT_ANY_MAX,
                                      &has_untracked, 0);
        }

        uint64_t effective_deadline = deadline;
        for (nfds_t i = 0; i < nfds; i++) {
            collect_timerfd_deadline_depth(fds[i].fd, fds[i].events,
                                           &effective_deadline, 0);
        }

        if (ev_count >= 1U && !has_untracked) {
            // Re-scan after snapshotting wait events to avoid lost wakeups.
            ready = 0;
            for (nfds_t i = 0; i < nfds; i++) {
                fds[i].revents = 0;
                if (fds[i].fd < 0) continue;
                short rev = 0;
                (void)silt_sys_desc_poll_ready(fds[i].fd, fds[i].events, &rev, NULL);
                fds[i].revents = rev;
                if (rev != 0) ready++;
            }
            if (ready > 0) {
                close_wait_events(events, ev_count);
                ret = ready;
                break;
            }
            if (sys_signal_epoch() != epoch) {
                close_wait_events(events, ev_count);
                ret = -EINTR;
                break;
            }
            NevaStatus st = (ev_count == 1U)
                ? sys_event_wait_epoch(events[0], effective_deadline, epoch)
                : sys_event_wait_any_epoch(events, (uint32_t)ev_count,
                                           effective_deadline, epoch);
            close_wait_events(events, ev_count);
            if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
                ret = -EINTR;
                break;
            }
            idle_iters = 0;
            continue;
        }

        if (ev_count == 0U && !has_untracked && effective_deadline != UINT64_MAX) {
            uint64_t rem = effective_deadline > now ? effective_deadline - now : 0;
            uint64_t ms64 = (rem + 999999ULL) / 1000000ULL;
            uint32_t ms = ms64 > 60000ULL ? 60000U : (uint32_t)ms64;
            sys_sleep(ms > 0 ? ms : 1U);
            if (sys_signal_epoch() != epoch) { ret = -EINTR; break; }
            idle_iters = 0;
            continue;
        }

        uint64_t step_ns = (idle_iters < 4U) ? 1000000ULL : 2000000ULL;
        if (effective_deadline != UINT64_MAX) {
            uint64_t rem = effective_deadline > now ? effective_deadline - now : 0;
            if (rem < step_ns) step_ns = rem;
        }
        if (ev_count >= 1U) {
            NevaStatus st = (ev_count == 1U)
                ? sys_event_wait_epoch(events[0], now + step_ns, epoch)
                : sys_event_wait_any_epoch(events, (uint32_t)ev_count,
                                           now + step_ns, epoch);
            close_wait_events(events, ev_count);
            if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
                ret = -EINTR;
                break;
            }
        } else {
            uint32_t ms = (uint32_t)((step_ns + 999999ULL) / 1000000ULL);
            sys_sleep(ms > 0 ? ms : 1U);
            if (sys_signal_epoch() != epoch) { ret = -EINTR; break; }
        }
        idle_iters++;
    }

    if (sigmask) {
        (void)silt_sys_rt_sigprocmask(2 /* SIG_SETMASK */, &oldmask, NULL, mask_bytes);
    }
    return ret;
}

long silt_sys_pselect6(int nfds, void* rfds_p, void* wfds_p, void* efds_p,
                       const struct timespec* ts, const void* sigmask_arg) {
    if (nfds < 0 || nfds > SILT_SYS_FD_MAX) return -EINVAL;
    fd_set* rfds = (fd_set*)rfds_p;
    fd_set* wfds = (fd_set*)wfds_p;
    fd_set* efds = (fd_set*)efds_p;

    struct pollfd pfds[SILT_SYS_FD_MAX];
    nfds_t count = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (rfds && FD_ISSET(fd, rfds)) ev |= POLLIN;
        if (wfds && FD_ISSET(fd, wfds)) ev |= POLLOUT;
        if (efds && FD_ISSET(fd, efds)) ev |= POLLPRI;
        if (ev) {
            if (!silt_sys_fd_get(fd, NULL)) return -EBADF;
            pfds[count++] = (struct pollfd){ .fd = fd, .events = ev };
        }
    }
    const struct {
        const sigset_t* ss;
        size_t ss_len;
    }* sm = sigmask_arg;
    long rc = silt_sys_ppoll(
        pfds, count, ts, sm ? sm->ss : NULL, sm ? sm->ss_len : 0);
    if (rc < 0) return rc;
    if (rfds) FD_ZERO(rfds);
    if (wfds) FD_ZERO(wfds);
    if (efds) FD_ZERO(efds);
    int total_bits = 0;
    for (nfds_t i = 0; i < count; i++) {
        if (rfds && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
            FD_SET(pfds[i].fd, rfds);
            total_bits++;
        }
        if (wfds && (pfds[i].revents & (POLLOUT | POLLERR))) {
            FD_SET(pfds[i].fd, wfds);
            total_bits++;
        }
        if (efds && (pfds[i].revents & POLLPRI)) {
            FD_SET(pfds[i].fd, efds);
            total_bits++;
        }
    }
    return total_bits;
}

long silt_sys_epoll_create1(int flags) {
    if ((flags & ~EPOLL_CLOEXEC) != 0) return -EINVAL;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
    silt_sys_lock(&g_event_lock);
    int slot = -1;
    for (uint32_t i = 0; i < SILT_EPOLL_MAX; i++) {
        if (!g_epolls[i].active) {
            g_epolls[i] = (SiltEpollInst){ .active = 1 };
            slot = (int)i;
            break;
        }
    }
    silt_sys_unlock(&g_event_lock);
    if (slot < 0) return -EMFILE;
    int d = silt_sys_desc_alloc(SILT_SYS_EPOLL, (uint32_t)(slot + 1), 0, O_RDONLY, NULL);
    if (d < 0) {
        silt_sys_lock(&g_event_lock);
        g_epolls[slot] = (SiltEpollInst){ 0 };
        silt_sys_unlock(&g_event_lock);
        return d;
    }
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & EPOLL_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    return fd;
}

long silt_sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event* ev) {
    SiltSysDesc* ed = silt_sys_fd_get(epfd, NULL);
    if (!ed) return -EBADF;
    if (ed->kind != SILT_SYS_EPOLL || ed->handle == 0 || ed->handle > SILT_EPOLL_MAX) {
        return -EINVAL;
    }
    if (fd == epfd) return -EINVAL;
    int cur_desc = silt_sys_fd_desc_index(fd);
    if (cur_desc < 0) return -EBADF;

    silt_sys_lock(&g_event_lock);
    SiltEpollInst* inst = &g_epolls[ed->handle - 1U];
    int found = -1, free_idx = -1;
    for (int i = 0; i < SILT_SYS_FD_MAX; i++) {
        if (inst->entries[i].in_use && inst->entries[i].fd == fd) {
            if (inst->entries[i].desc_idx != cur_desc) {
                inst->entries[i] = (SiltEpollEntry){ 0 };
                if (free_idx < 0) free_idx = i;
                continue;
            }
            found = i;
            break;
        }
        if (!inst->entries[i].in_use && free_idx < 0) free_idx = i;
    }
    long rc = -EINVAL;
    if (op == EPOLL_CTL_ADD) {
        if (!ev) rc = -EFAULT;
        else if (found >= 0) rc = -EEXIST;
        else if (free_idx < 0) rc = -ENOMEM;
        else {
            inst->entries[free_idx] = (SiltEpollEntry){
                .in_use = 1,
                .fd = fd,
                .desc_idx = cur_desc,
                .events = ev->events,
                .data = ev->data,
            };
            rc = 0;
        }
    } else if (op == EPOLL_CTL_MOD) {
        if (!ev) rc = -EFAULT;
        else if (found < 0) rc = -ENOENT;
        else {
            inst->entries[found].desc_idx = cur_desc;
            inst->entries[found].events = ev->events;
            inst->entries[found].data = ev->data;
            rc = 0;
        }
    } else if (op == EPOLL_CTL_DEL) {
        if (found < 0) rc = -ENOENT;
        else {
            inst->entries[found] = (SiltEpollEntry){ 0 };
            rc = 0;
        }
    }
    silt_sys_unlock(&g_event_lock);
    return rc;
}

long silt_sys_epoll_pwait(int epfd, struct epoll_event* events, int maxevents,
                          int timeout, const sigset_t* sigmask, size_t sigsetsize) {
    if (maxevents <= 0) return -EINVAL;
    if (!events) return -EFAULT;
    SiltSysDesc* ed = silt_sys_fd_get(epfd, NULL);
    if (!ed) return -EBADF;
    if (ed->kind != SILT_SYS_EPOLL || ed->handle == 0 || ed->handle > SILT_EPOLL_MAX) {
        return -EINVAL;
    }
    uint32_t ep_handle = ed->handle;
    uint64_t deadline_ns = (timeout > 0)
        ? silt_sys_now_ns() + (uint64_t)timeout * 1000000ULL : 0ULL;

    for (;;) {
        int snap_idx[SILT_SYS_FD_MAX];
        int snap_fd[SILT_SYS_FD_MAX];
        int snap_desc[SILT_SYS_FD_MAX];
        uint32_t snap_ev[SILT_SYS_FD_MAX];
        nfds_t snap_n = 0;

        silt_sys_lock(&g_event_lock);
        SiltEpollInst* inst = &g_epolls[ep_handle - 1U];
        for (int i = 0; i < SILT_SYS_FD_MAX; i++) {
            if (!inst->entries[i].in_use || inst->entries[i].events == 0) continue;
            snap_idx[snap_n] = i;
            snap_fd[snap_n] = inst->entries[i].fd;
            snap_desc[snap_n] = inst->entries[i].desc_idx;
            snap_ev[snap_n] = inst->entries[i].events;
            snap_n++;
        }
        silt_sys_unlock(&g_event_lock);

        struct pollfd pfds[SILT_SYS_FD_MAX];
        int entry_idx[SILT_SYS_FD_MAX];
        int entry_desc[SILT_SYS_FD_MAX];
        int stale_idx[SILT_SYS_FD_MAX];
        nfds_t count = 0;
        nfds_t stale_count = 0;
        for (nfds_t i = 0; i < snap_n; i++) {
            int cur_desc = silt_sys_fd_desc_index(snap_fd[i]);
            if (cur_desc < 0 || cur_desc != snap_desc[i]) {
                stale_idx[stale_count++] = i;
                continue;
            }
            short pev = 0;
            if (snap_ev[i] & EPOLLIN) pev |= POLLIN;
            if (snap_ev[i] & EPOLLOUT) pev |= POLLOUT;
            if (snap_ev[i] & EPOLLPRI) pev |= POLLPRI;
            if (pev == 0) continue;
            pfds[count] = (struct pollfd){ .fd = snap_fd[i], .events = pev };
            entry_desc[count] = snap_desc[i];
            entry_idx[count++] = snap_idx[i];
        }

        if (stale_count > 0) {
            silt_sys_lock(&g_event_lock);
            inst = &g_epolls[ep_handle - 1U];
            for (nfds_t k = 0; k < stale_count; k++) {
                nfds_t s = (nfds_t)stale_idx[k];
                SiltEpollEntry* e = &inst->entries[snap_idx[s]];
                if (e->in_use && e->fd == snap_fd[s] && e->desc_idx == snap_desc[s]) {
                    *e = (SiltEpollEntry){ 0 };
                }
            }
            silt_sys_unlock(&g_event_lock);
        }

        struct timespec ts = { 0 };
        const struct timespec* tsp = NULL;
        if (timeout == 0) {
            tsp = &ts;
        } else if (timeout > 0) {
            uint64_t now = silt_sys_now_ns();
            uint64_t rem = deadline_ns > now ? deadline_ns - now : 0ULL;
            ts.tv_sec = (time_t)(rem / 1000000000ULL);
            ts.tv_nsec = (long)(rem % 1000000000ULL);
            tsp = &ts;
        }
        long rc = silt_sys_ppoll(pfds, count, tsp, sigmask, sigsetsize);
        if (rc <= 0) return rc;

        int out = 0;
        silt_sys_lock(&g_event_lock);
        inst = &g_epolls[ep_handle - 1U];
        for (nfds_t i = 0; i < count; i++) {
            if (pfds[i].revents == 0) continue;
            SiltEpollEntry* e = &inst->entries[entry_idx[i]];
            if (!e->in_use || e->fd != pfds[i].fd || e->desc_idx != entry_desc[i]) {
                continue;
            }
            if ((pfds[i].revents & POLLNVAL) != 0) {
                *e = (SiltEpollEntry){ 0 };
                continue;
            }
            if (out >= maxevents) continue;
            uint32_t rev = 0;
            if (pfds[i].revents & POLLIN) rev |= EPOLLIN;
            if (pfds[i].revents & POLLOUT) rev |= EPOLLOUT;
            if (pfds[i].revents & POLLPRI) rev |= EPOLLPRI;
            if (pfds[i].revents & POLLHUP) rev |= EPOLLHUP;
            if (pfds[i].revents & POLLERR) rev |= EPOLLERR;
            if (rev != 0) {
                events[out++] = (struct epoll_event){ .events = rev, .data = e->data };
                if ((e->events & EPOLLONESHOT) != 0) e->events = 0;
            }
        }
        silt_sys_unlock(&g_event_lock);

        if (out > 0) return out;
        if (timeout == 0) return 0;
        if (timeout > 0 && silt_sys_now_ns() >= deadline_ns) return 0;
    }
}
