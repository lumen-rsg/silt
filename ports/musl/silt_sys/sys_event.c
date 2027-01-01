#include "silt_sys_internal.h"

#include <stdlib.h>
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
    uint32_t last_revents;
    epoll_data_t data;
    int16_t ws_slot;
    int16_t ws_aux_slot;
    uint8_t is_timerfd;
    uint8_t untracked;
    uint8_t need_check;
    uint8_t et_suppressed;
    uint8_t oneshot_disabled;
    uint32_t wake_gen;
} SiltEpollEntry;

typedef struct {
    uint32_t src_handle;
    uint32_t reg_handle;
    uint16_t ref_count;
} SiltWaitSetSlot;

typedef struct {
    int active;
    uint32_t waitset_handle;
    uint16_t active_count;
    uint16_t timerfd_count;
    uint16_t untracked_count;
    uint32_t wake_gen;
    uint16_t active_fds[SILT_SYS_FD_MAX];
    uint16_t active_pos[SILT_SYS_FD_MAX];
    SiltWaitSetSlot ws_slots[NEVA_WAITSET_MAX_ENTRIES];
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

// Lazily heap-allocated so processes that never use epoll avoid 768 KiB .bss
// and 64 dead page faults on first close() (SILT-C03 / SILT-C13).
static SiltEpollInst* g_epolls[SILT_EPOLL_MAX];
static volatile uint32_t g_epoll_active_count;
static SiltTimerInst g_timers[SILT_TIMER_MAX];
static SiltSfdInst g_sfds[SILT_SFD_MAX];
static volatile uint32_t g_sfd_active_count;
// Split into two 32-bit atomic words so MIPS32 links without 64-bit
// __atomic_fetch_{or,and}_8 helpers and signal-handler delivery stays lock-free.
static volatile uint32_t g_sfd_pending_lo;
static volatile uint32_t g_sfd_pending_hi;
static SiltSysLock g_event_lock;

static inline uint64_t sfd_pending_load(void) {
    uint32_t lo = __atomic_load_n(&g_sfd_pending_lo, __ATOMIC_ACQUIRE);
    uint32_t hi = __atomic_load_n(&g_sfd_pending_hi, __ATOMIC_ACQUIRE);
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void sfd_pending_set_sig(int sig) {
    unsigned int idx = (unsigned int)(sig - 1);
    if (idx < 32U) {
        (void)__atomic_fetch_or(&g_sfd_pending_lo, 1U << idx, __ATOMIC_RELEASE);
    } else if (idx < 64U) {
        (void)__atomic_fetch_or(
            &g_sfd_pending_hi, 1U << (idx - 32U), __ATOMIC_RELEASE);
    }
}

static inline void sfd_pending_clear_sig(int sig) {
    unsigned int idx = (unsigned int)(sig - 1);
    if (idx < 32U) {
        (void)__atomic_fetch_and(&g_sfd_pending_lo, ~(1U << idx), __ATOMIC_ACQ_REL);
    } else if (idx < 64U) {
        (void)__atomic_fetch_and(
            &g_sfd_pending_hi, ~(1U << (idx - 32U)), __ATOMIC_ACQ_REL);
    }
}

static short epoll_to_poll_events(uint32_t ev) {
    short pev = 0;
    if (ev & EPOLLIN) pev |= POLLIN;
    if (ev & EPOLLOUT) pev |= POLLOUT;
    if (ev & EPOLLPRI) pev |= POLLPRI;
#ifdef EPOLLRDHUP
    if (ev & EPOLLRDHUP) pev |= POLLRDHUP;
#endif
    return pev;
}

static uint32_t poll_to_epoll_events(short pev) {
    uint32_t rev = 0;
    if (pev & POLLIN) rev |= EPOLLIN;
    if (pev & POLLOUT) rev |= EPOLLOUT;
    if (pev & POLLPRI) rev |= EPOLLPRI;
#ifdef EPOLLRDHUP
    if (pev & POLLRDHUP) rev |= EPOLLRDHUP;
#endif
    if (pev & POLLHUP) rev |= EPOLLHUP;
    if (pev & POLLERR) rev |= EPOLLERR;
    return rev;
}

static int16_t epoll_ws_attach_locked(SiltEpollInst* inst, uint32_t src_ev,
                                      int src_is_owned) {
    if (!inst->waitset_handle || !src_ev) return -1;
    if (!src_is_owned) {
        for (uint32_t k = 0; k < NEVA_WAITSET_MAX_ENTRIES; k++) {
            if (inst->ws_slots[k].ref_count > 0U
                && inst->ws_slots[k].src_handle == src_ev) {
                inst->ws_slots[k].ref_count++;
                return (int16_t)k;
            }
        }
    }
    int free_slot = -1;
    for (uint32_t k = 0; k < NEVA_WAITSET_MAX_ENTRIES; k++) {
        if (inst->ws_slots[k].ref_count == 0U) {
            free_slot = (int)k;
            break;
        }
    }
    if (free_slot < 0) return -1;
    uint32_t reg = sys_handle_dup(src_ev, HANDLE_RIGHT_READ);
    if (!reg) return -1;
    (void)sys_handle_set_flags(reg, HANDLE_FLAG_CLOEXEC);
    NevaStatus st = sys_waitset_ctl(
        inst->waitset_handle, NEVA_WAITSET_CTL_ADD, reg,
        (uint64_t)(uint32_t)free_slot, 0);
    if (st != NEVA_STATUS_OK) {
        (void)sys_handle_close(reg);
        return -1;
    }
    inst->ws_slots[free_slot] = (SiltWaitSetSlot){
        .src_handle = src_is_owned ? 0U : src_ev,
        .reg_handle = reg,
        .ref_count = 1U,
    };
    return (int16_t)free_slot;
}

static void epoll_ws_detach_locked(SiltEpollInst* inst, int16_t slot) {
    if (slot < 0 || (uint32_t)slot >= NEVA_WAITSET_MAX_ENTRIES) return;
    SiltWaitSetSlot* ws = &inst->ws_slots[slot];
    if (ws->ref_count == 0U) return;
    ws->ref_count--;
    if (ws->ref_count == 0U) {
        if (inst->waitset_handle && ws->reg_handle) {
            (void)sys_waitset_ctl(
                inst->waitset_handle, NEVA_WAITSET_CTL_DEL,
                ws->reg_handle, 0, 0);
        }
        if (ws->reg_handle) (void)sys_handle_close(ws->reg_handle);
        *ws = (SiltWaitSetSlot){ 0 };
    }
}

static void epoll_ws_destroy_all_locked(SiltEpollInst* inst) {
    if (!inst) return;
    for (uint32_t k = 0; k < NEVA_WAITSET_MAX_ENTRIES; k++) {
        if (inst->ws_slots[k].reg_handle) {
            (void)sys_handle_close(inst->ws_slots[k].reg_handle);
        }
        inst->ws_slots[k] = (SiltWaitSetSlot){ 0 };
    }
    if (inst->waitset_handle) {
        (void)sys_handle_close(inst->waitset_handle);
        inst->waitset_handle = NEVA_INVALID_HANDLE;
    }
    for (uint16_t k = 0; k < inst->active_count; k++) {
        SiltEpollEntry* e = &inst->entries[inst->active_fds[k]];
        e->ws_slot = -1;
        e->ws_aux_slot = -1;
        e->need_check = 1U;
    }
}

static void epoll_entry_add_locked(SiltEpollInst* inst, int fd, int desc_idx,
                                   uint32_t events, epoll_data_t data,
                                   int16_t ws_slot, int16_t ws_aux_slot,
                                   uint8_t is_timerfd, uint8_t untracked) {
    uint16_t pos = inst->active_count++;
    inst->active_fds[pos] = (uint16_t)fd;
    inst->active_pos[fd] = pos;
    inst->wake_gen++;
    if (is_timerfd) inst->timerfd_count++;
    if (untracked) inst->untracked_count++;
    inst->entries[fd] = (SiltEpollEntry){
        .in_use = 1,
        .fd = fd,
        .desc_idx = desc_idx,
        .events = events,
        .last_revents = 0U,
        .data = data,
        .ws_slot = ws_slot,
        .ws_aux_slot = ws_aux_slot,
        .is_timerfd = is_timerfd,
        .untracked = untracked,
        .need_check = 1U,
        .et_suppressed = 0U,
        .oneshot_disabled = 0U,
        .wake_gen = inst->wake_gen,
    };
}

static void epoll_entry_remove_locked(SiltEpollInst* inst, int fd) {
    SiltEpollEntry* e = &inst->entries[fd];
    if (!e->in_use) return;
    epoll_ws_detach_locked(inst, e->ws_slot);
    epoll_ws_detach_locked(inst, e->ws_aux_slot);
    if (e->is_timerfd && inst->timerfd_count > 0U) inst->timerfd_count--;
    if (e->untracked && inst->untracked_count > 0U) inst->untracked_count--;
    uint16_t pos = inst->active_pos[fd];
    uint16_t last = --inst->active_count;
    if (pos != last) {
        uint16_t moved_fd = inst->active_fds[last];
        inst->active_fds[pos] = moved_fd;
        inst->active_pos[moved_fd] = pos;
    }
    inst->entries[fd] = (SiltEpollEntry){ 0 };
}

void silt_sys_event_reset_locks_in_child(void) {
    silt_sys_lock_reset(&g_event_lock);
    // Drop inherited parent WaitSet handles (which may reference parent
    // TGID-bound TCPIP events) so child epoll_pwait cleanly falls back to
    // silt_sys_ppoll using the child's own event handles.
    if (__atomic_load_n(&g_epoll_active_count, __ATOMIC_ACQUIRE) > 0U) {
        for (uint32_t i = 0; i < SILT_EPOLL_MAX; i++) {
            if (g_epolls[i]) epoll_ws_destroy_all_locked(g_epolls[i]);
        }
    }
}

static void sfd_signal_catcher(int neva_sig) {
    int sig = silt_neva_to_linux_sig(neva_sig);
    if (sig <= 0 || sig >= 64) return;
    uint64_t bit = 1ULL << (unsigned int)(sig - 1);
    sfd_pending_set_sig(sig);
    for (uint32_t i = 0; i < SILT_SFD_MAX; i++) {
        if (g_sfds[i].active && (g_sfds[i].mask_bits & bit) != 0
            && g_sfds[i].event_handle) {
            (void)sys_event_signal(g_sfds[i].event_handle, 1);
        }
    }
}

uint64_t silt_sys_signalfd_watched_mask(void) {
    if (__builtin_expect(
            __atomic_load_n(&g_sfd_active_count, __ATOMIC_ACQUIRE) == 0U, 1)) {
        return 0;
    }
    uint64_t m = 0;
    for (uint32_t i = 0; i < SILT_SFD_MAX; i++) {
        if (g_sfds[i].active) m |= g_sfds[i].mask_bits;
    }
    return m;
}

void silt_sys_epoll_release(uint32_t handle) {
    if (handle >= 1U && handle <= SILT_EPOLL_MAX) {
        silt_sys_lock(&g_event_lock);
        SiltEpollInst* inst = g_epolls[handle - 1U];
        g_epolls[handle - 1U] = NULL;
        if (inst) {
            epoll_ws_destroy_all_locked(inst);
            __atomic_fetch_sub(&g_epoll_active_count, 1U, __ATOMIC_RELEASE);
        }
        silt_sys_unlock(&g_event_lock);
        free(inst);
    }
}

void silt_sys_epoll_notify_fd_closed(int fd, int desc_idx) {
    if (fd < 0 || fd >= SILT_SYS_FD_MAX) return;
    if (__builtin_expect(
            __atomic_load_n(&g_epoll_active_count, __ATOMIC_ACQUIRE) == 0U, 1)) {
        return;
    }
    silt_sys_lock(&g_event_lock);
    for (uint32_t e = 0; e < SILT_EPOLL_MAX; e++) {
        SiltEpollInst* inst = g_epolls[e];
        if (!inst || !inst->active) continue;
        SiltEpollEntry* ent = &inst->entries[fd];
        if (ent->in_use && (desc_idx < 0 || ent->desc_idx == desc_idx)) {
            epoll_entry_remove_locked(inst, fd);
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
        int was_active = g_sfds[handle - 1U].active;
        uint32_t ev = g_sfds[handle - 1U].event_handle;
        g_sfds[handle - 1U] = (SiltSfdInst){ 0 };
        if (was_active) {
            __atomic_fetch_sub(&g_sfd_active_count, 1U, __ATOMIC_RELEASE);
        }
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
                uint8_t batch[512];
                for (;;) {
                    int64_t bgot = (int64_t)sys_rpc(
                        d->handle, BYTE_STREAM_RPC_READ,
                        (uint64_t)(uintptr_t)batch, sizeof(batch));
                    if (bgot < 8) break;
                    size_t cnt = (size_t)bgot / 8U;
                    for (size_t k = 0; k < cnt; k++) {
                        uint64_t more = eventfd_read_u64_le(batch + k * 8U);
                        if (total > UINT64_MAX - 1U - more) total = UINT64_MAX - 1U;
                        else total += more;
                    }
                    if ((size_t)bgot < sizeof(batch)) break;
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
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_TIMERFD || d->handle == 0 || d->handle > SILT_TIMER_MAX) {
        silt_sys_fd_release(di);
        return -EINVAL;
    }
    if (!new_v) {
        silt_sys_fd_release(di);
        return -EFAULT;
    }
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
    silt_sys_fd_release(di);
    return 0;
}

long silt_sys_timerfd_gettime(int fd, struct itimerspec* curr_v) {
    if (!curr_v) return -EFAULT;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_TIMERFD || d->handle == 0 || d->handle > SILT_TIMER_MAX) {
        silt_sys_fd_release(di);
        return -EINVAL;
    }
    silt_sys_lock(&g_event_lock);
    SiltTimerInst snap = g_timers[d->handle - 1U];
    silt_sys_unlock(&g_event_lock);
    silt_sys_fd_release(di);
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
    int pinned_di = -1;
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
        __atomic_fetch_add(&g_sfd_active_count, 1U, __ATOMIC_RELEASE);
        silt_sys_unlock(&g_event_lock);
        int d = silt_sys_desc_alloc(
            SILT_SYS_SIGNALFD, (uint32_t)(slot + 1), 0,
            O_RDONLY | ((flags & SFD_NONBLOCK) ? O_NONBLOCK : 0), NULL);
        if (d < 0) {
            silt_sys_lock(&g_event_lock);
            g_sfds[slot] = (SiltSfdInst){ 0 };
            __atomic_fetch_sub(&g_sfd_active_count, 1U, __ATOMIC_RELEASE);
            silt_sys_unlock(&g_event_lock);
            (void)sys_handle_close(ev);
            return d;
        }
        ret_fd = silt_sys_fd_alloc_from(d, 0, (flags & SFD_CLOEXEC) ? FD_CLOEXEC : 0);
        if (ret_fd < 0) { silt_sys_desc_release(d); return ret_fd; }
        ev_handle = ev;
    } else {
        SiltSysDesc* pinned = silt_sys_fd_acquire(fd, &pinned_di, NULL);
        if (!pinned) return -EBADF;
        if (pinned->kind != SILT_SYS_SIGNALFD || pinned->handle == 0
            || pinned->handle > SILT_SFD_MAX) {
            silt_sys_fd_release(pinned_di);
            return -EINVAL;
        }
        silt_sys_lock(&g_event_lock);
        g_sfds[pinned->handle - 1U].mask_bits = m;
        ev_handle = g_sfds[pinned->handle - 1U].event_handle;
        silt_sys_unlock(&g_event_lock);
    }

    for (int sig = 1; sig < 64; sig++) {
        if ((m & (1ULL << (unsigned int)(sig - 1))) != 0) {
            int ns = silt_linux_to_neva_sig(sig);
            if (ns > 0 && ns < 64) {
                (void)neva_signal_action(
                    ns, (uint64_t)(uintptr_t)sfd_signal_catcher, 0, 1, NULL);
            }
        }
    }
    if ((sfd_pending_load() & m) != 0 && ev_handle) {
        (void)sys_event_signal(ev_handle, 1);
    }
    if (pinned_di >= 0) silt_sys_fd_release(pinned_di);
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

    uint64_t avail = sfd_pending_load() & mask_bits;
    if (avail == 0) {
        if (d->status_flags & O_NONBLOCK) return -EAGAIN;
        while ((sfd_pending_load() & mask_bits) == 0) {
            if (ev_handle) {
                (void)sys_event_wait(ev_handle, NEVA_DEADLINE_INFINITE, 0);
            } else {
                sys_sleep(5);
            }
        }
        avail = sfd_pending_load() & mask_bits;
    }

    int sig = 1;
    while (sig < 64 && (avail & (1ULL << (unsigned int)(sig - 1))) == 0) sig++;
    if (sig >= 64) return -EAGAIN;

    sfd_pending_clear_sig(sig);
    if ((sfd_pending_load() & mask_bits) == 0
        && ev_handle) {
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
    SiltEpollInst* inst = g_epolls[ep_handle - 1U];
    if (inst && inst->active) {
        for (uint16_t k = 0; k < inst->active_count; k++) {
            int i = (int)inst->active_fds[k];
            if (!inst->entries[i].in_use || inst->entries[i].oneshot_disabled
                || inst->entries[i].events == 0) {
                continue;
            }
            short pev = epoll_to_poll_events(inst->entries[i].events);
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
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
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
                if (res.value & NEVA_TTY_READY_HUNG_UP) {
                    rev |= POLLHUP;
#ifdef POLLRDHUP
                    if (events & POLLRDHUP) rev |= POLLRDHUP;
#endif
                }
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
                if (res.value & NEVA_TTY_READY_HUNG_UP) {
                    rev |= POLLHUP;
#ifdef POLLRDHUP
                    if (events & POLLRDHUP) rev |= POLLRDHUP;
#endif
                }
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
                    if (d->kind == SILT_SYS_PIPE_WRITE) {
                        rev |= POLLERR;
                    } else {
                        rev |= POLLHUP;
#ifdef POLLRDHUP
                        if (events & POLLRDHUP) rev |= POLLRDHUP;
#endif
                    }
                }
            }
            waitable = 1;
            break;
        }
        case SILT_SYS_SOCKETPAIR: {
            if (!d->handle) {
                rev |= POLLHUP;
#ifdef POLLRDHUP
                if (events & POLLRDHUP) rev |= POLLRDHUP;
#endif
            } else {
                int64_t r = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
                if (r < 0) rev |= POLLERR;
                else {
                    if ((events & POLLIN) && (r & NEVA_BYTE_STREAM_READABLE)) rev |= POLLIN;
                    if (r & NEVA_BYTE_STREAM_PEER_CLOSED) {
                        rev |= POLLHUP;
#ifdef POLLRDHUP
                        if (events & POLLRDHUP) rev |= POLLRDHUP;
#endif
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
        case SILT_SYS_UNIX_DGRAM:
            (void)silt_sys_unix_dgram_poll_ready(d, events, &rev, &waitable);
            break;
        case SILT_SYS_NETLINK:
            (void)silt_sys_netlink_poll_ready(d, events, &rev, &waitable);
            break;
        case SILT_SYS_EVENTFD: {
            if ((events & (POLLIN | POLLRDNORM)) != 0 && d->handle) {
                int64_t rq = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
                if (rq >= 0 && ((uint64_t)rq & NEVA_BYTE_STREAM_READABLE) != 0) {
                    rev |= (short)(events & (POLLIN | POLLRDNORM));
                }
            }
            if ((events & (POLLOUT | POLLWRNORM)) != 0 && d->aux_handle) {
                int64_t wq = (int64_t)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_QUERY, 0, 0);
                if (wq >= 0 && ((uint64_t)wq & NEVA_BYTE_STREAM_WRITABLE) != 0) {
                    rev |= (short)(events & (POLLOUT | POLLWRNORM));
                }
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
                silt_sys_lock(&g_event_lock);
                uint64_t mask_bits = g_sfds[d->handle - 1U].mask_bits;
                silt_sys_unlock(&g_event_lock);
                if ((events & POLLIN) && (sfd_pending_load() & mask_bits) != 0) {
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
    silt_sys_fd_release(di);
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = waitable;
    return 0;
}

int silt_sys_desc_poll_ready(int fd, short events, short* revents_out, int* waitable_out) {
    return desc_poll_ready_depth(fd, events, revents_out, waitable_out, 0);
}

uint32_t silt_sys_desc_dup_wait_event(int fd, short events) {
    (void)events;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return NEVA_INVALID_HANDLE;
    uint32_t out = NEVA_INVALID_HANDLE;
    if (d->kind == SILT_SYS_TTY || d->kind == SILT_SYS_PTY_SLAVE) {
        NevaServiceResult r = sys_service_call(
            d->handle, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (r.status == NEVA_STATUS_OK) out = r.handle;
    } else if (d->kind == SILT_SYS_PTY_MASTER) {
        NevaServiceResult r = sys_service_call(
            d->handle, PTY_MASTER_RPC_DUP_STATE_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (r.status == NEVA_STATUS_OK) out = r.handle;
    } else if (d->kind == SILT_SYS_PIPE_READ || d->kind == SILT_SYS_PIPE_WRITE) {
        int64_t ev = (int64_t)sys_rpc(
            d->handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        if (ev > 0 && ev <= UINT32_MAX) out = (uint32_t)ev;
    } else if (d->kind == SILT_SYS_SOCKETPAIR) {
        uint32_t h = ((events & POLLOUT) && !(events & POLLIN) && d->aux_handle)
            ? d->aux_handle : d->handle;
        if (h) {
            int64_t ev = (int64_t)sys_rpc(
                h, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
            if (ev > 0 && ev <= UINT32_MAX) out = (uint32_t)ev;
        }
    } else if (d->kind == SILT_SYS_UNIX_LISTEN || d->kind == SILT_SYS_UNIX_DGRAM) {
        if (d->handle) {
            int64_t ev = (int64_t)sys_rpc(
                d->handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
            if (ev > 0 && ev <= UINT32_MAX) out = (uint32_t)ev;
        }
    } else if (d->kind == SILT_SYS_SOCKET) {
        out = silt_sys_socket_dup_wait_event();
    } else if (d->kind == SILT_SYS_EVENTFD) {
        uint32_t h = ((events & POLLOUT) && !(events & POLLIN) && d->aux_handle)
            ? d->aux_handle : d->handle;
        if (h) {
            int64_t ev = (int64_t)sys_rpc(h, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
            if (ev > 0 && ev <= UINT32_MAX) out = (uint32_t)ev;
        }
    } else if (d->kind == SILT_SYS_SIGNALFD && d->handle >= 1U && d->handle <= SILT_SFD_MAX) {
        silt_sys_lock(&g_event_lock);
        uint32_t ev = g_sfds[d->handle - 1U].event_handle;
        silt_sys_unlock(&g_event_lock);
        if (ev) out = sys_handle_dup(ev, HANDLE_RIGHT_READ);
    } else if (d->kind == SILT_SYS_SND_DSP) {
        out = silt_sys_snd_dup_wait_event();
    }
    silt_sys_fd_release(di);
    return out;
}

static uint32_t desc_get_wait_event(SiltSysDesc* d, short events,
                                    int* owned_out, int* newly_acquired_out) {
    *owned_out = 0;
    if (!d) return NEVA_INVALID_HANDLE;
    if (d->kind == SILT_SYS_SOCKET) {
        return silt_sys_socket_wait_event_cached_ex(newly_acquired_out);
    }
    if (d->kind == SILT_SYS_TTY || d->kind == SILT_SYS_PTY_SLAVE
        || d->kind == SILT_SYS_PTY_MASTER || d->kind == SILT_SYS_PIPE_READ
        || d->kind == SILT_SYS_PIPE_WRITE || d->kind == SILT_SYS_UNIX_LISTEN
        || d->kind == SILT_SYS_UNIX_DGRAM || d->kind == SILT_SYS_SOCKETPAIR
        || d->kind == SILT_SYS_EVENTFD) {
        // Only SILT_SYS_SOCKETPAIR has two distinct ByteStreams; SILT_SYS_EVENTFD
        // shares one ByteStream (d->handle / d->aux_handle) with one change event.
        int use_aux = (d->kind == SILT_SYS_SOCKETPAIR)
            && (events & POLLOUT) && !(events & POLLIN) && d->aux_handle;
        uint32_t* slot = use_aux ? &d->aux_wait_event : &d->wait_event;
        uint32_t cached = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (__builtin_expect(cached != NEVA_INVALID_HANDLE, 1)) return cached;

        uint32_t fresh = NEVA_INVALID_HANDLE;
        if (d->kind == SILT_SYS_TTY || d->kind == SILT_SYS_PTY_SLAVE) {
            NevaServiceResult r = sys_service_call(
                d->handle, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            if (r.status == NEVA_STATUS_OK) fresh = r.handle;
        } else if (d->kind == SILT_SYS_PTY_MASTER) {
            NevaServiceResult r = sys_service_call(
                d->handle, PTY_MASTER_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            if (r.status == NEVA_STATUS_OK) fresh = r.handle;
        } else {
            uint32_t h = use_aux ? d->aux_handle : d->handle;
            if (h) {
                int64_t ev = (int64_t)sys_rpc(
                    h, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
                if (ev > 0 && ev <= UINT32_MAX) fresh = (uint32_t)ev;
            }
        }
        if (!fresh) return NEVA_INVALID_HANDLE;
        if (newly_acquired_out) *newly_acquired_out = 1;
        (void)sys_handle_set_flags(fresh, HANDLE_FLAG_CLOEXEC);
        uint32_t expected = NEVA_INVALID_HANDLE;
        if (!__atomic_compare_exchange_n(slot, &expected, fresh, 0,
                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            (void)sys_handle_close(fresh);
            return expected;
        }
        return fresh;
    }
    if (d->kind == SILT_SYS_SIGNALFD && d->handle >= 1U && d->handle <= SILT_SFD_MAX) {
        silt_sys_lock(&g_event_lock);
        uint32_t ev = g_sfds[d->handle - 1U].event_handle;
        silt_sys_unlock(&g_event_lock);
        *owned_out = 1;
        if (newly_acquired_out) *newly_acquired_out = 1;
        return ev ? sys_handle_dup(ev, HANDLE_RIGHT_READ) : NEVA_INVALID_HANDLE;
    }
    if (d->kind == SILT_SYS_SND_DSP) {
        *owned_out = 1;
        if (newly_acquired_out) *newly_acquired_out = 1;
        return silt_sys_snd_dup_wait_event();
    }
    return NEVA_INVALID_HANDLE;
}

static void close_wait_events(const uint32_t* events, const uint8_t* owned, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (owned[i] && events[i]) (void)sys_handle_close(events[i]);
    }
}

static int16_t append_wait_event(uint32_t h, int is_owned, uint32_t* out,
                                 uint8_t* owned, size_t* count, size_t cap,
                                 int* has_untracked) {
    if (!h) {
        *has_untracked = 1;
        return -1;
    }
    if (!is_owned) {
        for (size_t k = 0; k < *count; k++) {
            if (out[k] == h) return (int16_t)k;
        }
    }
    if (*count >= cap) {
        if (is_owned) (void)sys_handle_close(h);
        *has_untracked = 1;
        return -1;
    }
    size_t idx = (*count)++;
    out[idx] = h;
    owned[idx] = (uint8_t)is_owned;
    return (int16_t)idx;
}

static int16_t collect_wait_events_depth(int fd, short events, uint32_t* out,
                                         uint8_t* owned, size_t* count, size_t cap,
                                         int* has_untracked, int* acquired_new,
                                         int depth) {
    if (fd < 0) return -1;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -1;
    if (d->kind == SILT_SYS_EPOLL) {
        if (depth >= 2 || d->handle == 0 || d->handle > SILT_EPOLL_MAX) {
            *has_untracked = 1;
            silt_sys_fd_release(di);
            return -1;
        }
        struct pollfd children[SILT_SYS_FD_MAX];
        size_t n = snapshot_epoll_children(d->handle, children);
        silt_sys_fd_release(di);
        for (size_t i = 0; i < n; i++) {
            (void)collect_wait_events_depth(
                children[i].fd, children[i].events,
                out, owned, count, cap, has_untracked, acquired_new, depth + 1);
        }
        return -1;
    }
    if (d->kind == SILT_SYS_TIMERFD) {
        silt_sys_fd_release(di);
        return -1;
    }
    int is_owned = 0;
    uint32_t h = desc_get_wait_event(d, events, &is_owned, acquired_new);
    int16_t slot = append_wait_event(
        h, is_owned, out, owned, count, cap, has_untracked);
    if (d->kind == SILT_SYS_SOCKETPAIR
        && (events & POLLIN) && (events & POLLOUT) && d->aux_handle) {
        int aux_owned = 0;
        uint32_t aux_h = desc_get_wait_event(
            d, POLLOUT, &aux_owned, acquired_new);
        (void)append_wait_event(
            aux_h, aux_owned, out, owned, count, cap, has_untracked);
        silt_sys_fd_release(di);
        return -1;
    }
    silt_sys_fd_release(di);
    return slot;
}

static void collect_timerfd_deadline_depth(int fd, short events,
                                           uint64_t* effective_deadline,
                                           int depth) {
    if (fd < 0 || (events & (POLLIN | POLLRDNORM)) == 0) return;
    int tdi = -1;
    SiltSysDesc* td = silt_sys_fd_acquire(fd, &tdi, NULL);
    if (!td) return;
    if (td->kind == SILT_SYS_TIMERFD
        && td->handle >= 1U && td->handle <= SILT_TIMER_MAX) {
        silt_sys_lock(&g_event_lock);
        SiltTimerInst snap = g_timers[td->handle - 1U];
        silt_sys_unlock(&g_event_lock);
        silt_sys_fd_release(tdi);
        if (snap.armed && snap.deadline_ns != 0) {
            uint64_t clk_now = timerfd_now_ns(snap.clockid);
            uint64_t rem = snap.deadline_ns > clk_now ? snap.deadline_ns - clk_now : 0;
            uint64_t mono_now = silt_sys_now_ns();
            uint64_t mono_dl = (UINT64_MAX - mono_now < rem) ? UINT64_MAX : mono_now + rem;
            if (*effective_deadline == UINT64_MAX || mono_dl < *effective_deadline) {
                *effective_deadline = mono_dl;
            }
        }
        return;
    }
    if (td->kind == SILT_SYS_EPOLL && depth < 2
        && td->handle >= 1U && td->handle <= SILT_EPOLL_MAX) {
        struct pollfd children[SILT_SYS_FD_MAX];
        size_t n = snapshot_epoll_children(td->handle, children);
        silt_sys_fd_release(tdi);
        for (size_t i = 0; i < n; i++) {
            collect_timerfd_deadline_depth(children[i].fd, children[i].events,
                                           effective_deadline, depth + 1);
        }
        return;
    }
    silt_sys_fd_release(tdi);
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

        uint32_t events[NEVA_WAITSET_MAX_ENTRIES];
        uint8_t ev_owned[NEVA_WAITSET_MAX_ENTRIES];
        int16_t fd_ev_slot[SILT_SYS_FD_MAX];
        size_t ev_count = 0;
        int has_untracked = 0;
        int acquired_new = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            int16_t slot = -1;
            if (fds[i].fd >= 0) {
                slot = collect_wait_events_depth(
                    fds[i].fd, fds[i].events, events,
                    ev_owned, &ev_count, NEVA_WAITSET_MAX_ENTRIES,
                    &has_untracked, &acquired_new, 0);
            }
            if (i < SILT_SYS_FD_MAX) fd_ev_slot[i] = slot;
        }

        uint64_t effective_deadline = deadline;
        for (nfds_t i = 0; i < nfds; i++) {
            collect_timerfd_deadline_depth(fds[i].fd, fds[i].events,
                                           &effective_deadline, 0);
        }

        if (ev_count >= 1U && ev_count <= NEVA_EVENT_WAIT_ANY_MAX && !has_untracked) {
            // Re-scan when a new wait event was acquired after scan 1 or when
            // multithreaded (prevents lost wakeups on shared events).
            if (acquired_new || silt_sys_is_multithreaded()) {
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
                    close_wait_events(events, ev_owned, ev_count);
                    ret = ready;
                    break;
                }
                if (sys_signal_epoch() != epoch) {
                    close_wait_events(events, ev_owned, ev_count);
                    ret = -EINTR;
                    break;
                }
            }
            // SILT-C13 / NV-H17: Use SYS_EVENT_WAIT_ANY_EX to obtain the exact
            // woken event bitmask so post-wake scan only checks woken FDs.
            // Falls back cleanly to sys_event_wait_any_epoch on older kernels.
            uint32_t ready_idx = NEVA_EVENT_INDEX_NONE;
            uint64_t ready_mask = 0;
            NevaStatus st = sys_event_wait_any_ex(
                events, (uint32_t)ev_count, effective_deadline,
                EVENT_WAIT_SIGNAL_EPOCH, epoch, &ready_idx, &ready_mask);
            if (st == NEVA_STATUS_NOT_SUPPORTED) {
                st = sys_event_wait_any_epoch(
                    events, (uint32_t)ev_count, effective_deadline, epoch);
                ready_mask = 0;
            }
            close_wait_events(events, ev_owned, ev_count);
            if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
                ret = -EINTR;
                break;
            }
            if (st == NEVA_STATUS_OK && ready_mask != 0ULL
                && nfds <= SILT_SYS_FD_MAX) {
                ready = 0;
                for (nfds_t i = 0; i < nfds; i++) {
                    fds[i].revents = 0;
                    if (fds[i].fd < 0) continue;
                    int16_t s = fd_ev_slot[i];
                    if (s >= 0 && ((ready_mask >> (unsigned int)s) & 1ULL) == 0ULL) {
                        continue;
                    }
                    short rev = 0;
                    (void)silt_sys_desc_poll_ready(fds[i].fd, fds[i].events, &rev, NULL);
                    fds[i].revents = rev;
                    if (rev != 0) ready++;
                }
                if (ready > 0) {
                    ret = ready;
                    break;
                }
            }
            idle_iters = 0;
            continue;
        }

        if (ev_count > NEVA_EVENT_WAIT_ANY_MAX && !has_untracked) {
            // >32 unique waitable events (33..128): use a temporary kernel
            // WaitSet instead of 500 Hz polling (SILT-C13 / NV-H17).
            int64_t ws = sys_waitset_create((uint32_t)ev_count, 0);
            if (ws > 0) {
                uint32_t ws_h = (uint32_t)ws;
                int ws_ok = 1;
                for (size_t k = 0; k < ev_count; k++) {
                    NevaStatus cst = sys_waitset_ctl(
                        ws_h, NEVA_WAITSET_CTL_ADD, events[k], (uint64_t)k, 0);
                    if (cst != NEVA_STATUS_OK) {
                        ws_ok = 0;
                        break;
                    }
                }
                if (ws_ok) {
                    ready = 0;
                    for (nfds_t i = 0; i < nfds; i++) {
                        fds[i].revents = 0;
                        if (fds[i].fd < 0) continue;
                        short rev = 0;
                        (void)silt_sys_desc_poll_ready(
                            fds[i].fd, fds[i].events, &rev, NULL);
                        fds[i].revents = rev;
                        if (rev != 0) ready++;
                    }
                    if (ready > 0) {
                        (void)sys_handle_close(ws_h);
                        close_wait_events(events, ev_owned, ev_count);
                        ret = ready;
                        break;
                    }
                    if (sys_signal_epoch() != epoch) {
                        (void)sys_handle_close(ws_h);
                        close_wait_events(events, ev_owned, ev_count);
                        ret = -EINTR;
                        break;
                    }
                    NevaWaitSetReadyItem items[NEVA_WAITSET_MAX_ENTRIES];
                    int64_t nready = sys_waitset_wait(
                        ws_h, items, NEVA_WAITSET_MAX_ENTRIES,
                        effective_deadline, EVENT_WAIT_SIGNAL_EPOCH, epoch);
                    (void)sys_handle_close(ws_h);
                    close_wait_events(events, ev_owned, ev_count);
                    if (nready == (int64_t)NEVA_STATUS_INTERRUPTED
                        || sys_signal_epoch() != epoch) {
                        ret = -EINTR;
                        break;
                    }
                    if (nready > 0 && nfds <= SILT_SYS_FD_MAX) {
                        uint64_t woke_lo = 0, woke_hi = 0;
                        for (int64_t j = 0; j < nready; j++) {
                            uint64_t key = items[j].key;
                            if (key < 64ULL) woke_lo |= (1ULL << key);
                            else if (key < 128ULL) woke_hi |= (1ULL << (key - 64ULL));
                        }
                        ready = 0;
                        for (nfds_t i = 0; i < nfds; i++) {
                            fds[i].revents = 0;
                            if (fds[i].fd < 0) continue;
                            int16_t s = fd_ev_slot[i];
                            if (s >= 0) {
                                uint64_t w = (s < 64) ? woke_lo : woke_hi;
                                if (((w >> (unsigned int)(s & 63)) & 1ULL) == 0ULL) {
                                    continue;
                                }
                            }
                            short rev = 0;
                            (void)silt_sys_desc_poll_ready(
                                fds[i].fd, fds[i].events, &rev, NULL);
                            fds[i].revents = rev;
                            if (rev != 0) ready++;
                        }
                        if (ready > 0) {
                            ret = ready;
                            break;
                        }
                    }
                    idle_iters = 0;
                    continue;
                }
                (void)sys_handle_close(ws_h);
            }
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
            uint32_t wait_n = ev_count > NEVA_EVENT_WAIT_ANY_MAX
                ? NEVA_EVENT_WAIT_ANY_MAX : (uint32_t)ev_count;
            NevaStatus st = sys_event_wait_any_epoch(
                events, wait_n, now + step_ns, epoch);
            close_wait_events(events, ev_owned, ev_count);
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
            if (silt_sys_fd_desc_index(fd) < 0) return -EBADF;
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
    SiltEpollInst* fresh = (SiltEpollInst*)calloc(1, sizeof(*fresh));
    if (!fresh) return -ENOMEM;
    fresh->active = 1;
    int64_t ws = sys_waitset_create(NEVA_WAITSET_MAX_ENTRIES, 0);
    if (ws > 0 && ws <= UINT32_MAX) {
        (void)sys_handle_set_flags((uint32_t)ws, HANDLE_FLAG_CLOEXEC);
        fresh->waitset_handle = (uint32_t)ws;
    }
    silt_sys_lock(&g_event_lock);
    int slot = -1;
    for (uint32_t i = 0; i < SILT_EPOLL_MAX; i++) {
        if (!g_epolls[i]) {
            g_epolls[i] = fresh;
            __atomic_fetch_add(&g_epoll_active_count, 1U, __ATOMIC_RELEASE);
            slot = (int)i;
            break;
        }
    }
    silt_sys_unlock(&g_event_lock);
    if (slot < 0) {
        if (fresh->waitset_handle) (void)sys_handle_close(fresh->waitset_handle);
        free(fresh);
        return -EMFILE;
    }
    int d = silt_sys_desc_alloc(SILT_SYS_EPOLL, (uint32_t)(slot + 1), 0, O_RDONLY, NULL);
    if (d < 0) {
        silt_sys_epoll_release((uint32_t)(slot + 1));
        return d;
    }
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & EPOLL_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    return fd;
}

long silt_sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event* ev) {
    int edi = -1;
    SiltSysDesc* ed = silt_sys_fd_acquire(epfd, &edi, NULL);
    if (!ed) return -EBADF;
    if (ed->kind != SILT_SYS_EPOLL || ed->handle == 0 || ed->handle > SILT_EPOLL_MAX) {
        silt_sys_fd_release(edi);
        return -EINVAL;
    }
    if (fd == epfd) {
        silt_sys_fd_release(edi);
        return -EINVAL;
    }
    if (fd < 0 || fd >= SILT_SYS_FD_MAX) {
        silt_sys_fd_release(edi);
        return -EBADF;
    }
    int cur_desc = -1;
    SiltSysDesc* target = silt_sys_fd_acquire(fd, &cur_desc, NULL);
    if (!target || cur_desc < 0) {
        silt_sys_fd_release(edi);
        return -EBADF;
    }

    uint32_t ev1 = NEVA_INVALID_HANDLE;
    uint32_t ev2 = NEVA_INVALID_HANDLE;
    int ev1_owned = 0, ev2_owned = 0;
    uint8_t is_timerfd = 0;
    int want_waitset = 0;
    if ((op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD) && ev != NULL) {
        is_timerfd = (target->kind == SILT_SYS_TIMERFD) ? 1U : 0U;
        if (!is_timerfd && target->kind != SILT_SYS_EPOLL) {
            short pev = epoll_to_poll_events(ev->events);
            want_waitset = 1;
            ev1 = desc_get_wait_event(target, pev, &ev1_owned, NULL);
            if (target->kind == SILT_SYS_SOCKETPAIR
                && (pev & POLLIN) && (pev & POLLOUT) && target->aux_handle) {
                ev2 = desc_get_wait_event(target, POLLOUT, &ev2_owned, NULL);
            }
        }
    }
    silt_sys_fd_release(cur_desc);

    silt_sys_lock(&g_event_lock);
    SiltEpollInst* inst = g_epolls[ed->handle - 1U];
    if (!inst || !inst->active) {
        silt_sys_unlock(&g_event_lock);
        if (ev1_owned && ev1) (void)sys_handle_close(ev1);
        if (ev2_owned && ev2) (void)sys_handle_close(ev2);
        silt_sys_fd_release(edi);
        return -EBADF;
    }
    SiltEpollEntry* ent = &inst->entries[fd];
    int found = 0;
    if (ent->in_use) {
        if (ent->desc_idx != cur_desc) {
            epoll_entry_remove_locked(inst, fd);
        } else {
            found = 1;
        }
    }
    long rc = -EINVAL;
    if (op == EPOLL_CTL_ADD) {
        if (!ev) rc = -EFAULT;
        else if (found) rc = -EEXIST;
        else {
            int16_t s1 = -1, s2 = -1;
            uint8_t untracked = 0;
            if (!is_timerfd && inst->waitset_handle != NEVA_INVALID_HANDLE) {
                if (!want_waitset || !ev1) {
                    untracked = 1U;
                } else {
                    s1 = epoll_ws_attach_locked(inst, ev1, ev1_owned);
                    if (s1 < 0) {
                        untracked = 1U;
                    } else if (ev2) {
                        s2 = epoll_ws_attach_locked(inst, ev2, ev2_owned);
                        if (s2 < 0) {
                            epoll_ws_detach_locked(inst, s1);
                            s1 = -1;
                            untracked = 1U;
                        }
                    }
                }
            }
            epoll_entry_add_locked(inst, fd, cur_desc, ev->events, ev->data,
                                   s1, s2, is_timerfd, untracked);
            rc = 0;
        }
    } else if (op == EPOLL_CTL_MOD) {
        if (!ev) rc = -EFAULT;
        else if (!found) rc = -ENOENT;
        else {
            epoll_ws_detach_locked(inst, ent->ws_slot);
            epoll_ws_detach_locked(inst, ent->ws_aux_slot);
            if (ent->is_timerfd && inst->timerfd_count > 0U) inst->timerfd_count--;
            if (ent->untracked && inst->untracked_count > 0U) inst->untracked_count--;
            int16_t s1 = -1, s2 = -1;
            uint8_t untracked = 0;
            if (!is_timerfd && inst->waitset_handle != NEVA_INVALID_HANDLE) {
                if (!want_waitset || !ev1) {
                    untracked = 1U;
                } else {
                    s1 = epoll_ws_attach_locked(inst, ev1, ev1_owned);
                    if (s1 < 0) {
                        untracked = 1U;
                    } else if (ev2) {
                        s2 = epoll_ws_attach_locked(inst, ev2, ev2_owned);
                        if (s2 < 0) {
                            epoll_ws_detach_locked(inst, s1);
                            s1 = -1;
                            untracked = 1U;
                        }
                    }
                }
            }
            ent->desc_idx = cur_desc;
            ent->events = ev->events;
            ent->last_revents = 0U;
            ent->data = ev->data;
            ent->ws_slot = s1;
            ent->ws_aux_slot = s2;
            ent->is_timerfd = is_timerfd;
            ent->untracked = untracked;
            ent->need_check = 1U;
            ent->et_suppressed = 0U;
            ent->oneshot_disabled = 0U;
            ent->wake_gen = ++inst->wake_gen;
            if (is_timerfd) inst->timerfd_count++;
            if (untracked) inst->untracked_count++;
            rc = 0;
        }
    } else if (op == EPOLL_CTL_DEL) {
        if (!found) rc = -ENOENT;
        else {
            epoll_entry_remove_locked(inst, fd);
            rc = 0;
        }
    }
    silt_sys_unlock(&g_event_lock);
    if (ev1_owned && ev1) (void)sys_handle_close(ev1);
    if (ev2_owned && ev2) (void)sys_handle_close(ev2);
    silt_sys_fd_release(edi);
    return rc;
}

static long epoll_pwait_waitset(uint32_t ep_handle, struct epoll_event* events,
                                int maxevents, int timeout,
                                uint64_t deadline_ns,
                                const sigset_t* sigmask, size_t sigsetsize) {
    uint64_t epoch = sys_signal_epoch();
    sigset_t oldmask;
    size_t mask_bytes = sigsetsize ? sigsetsize : sizeof(uint64_t);
    if (sigmask) {
        long mrc = silt_sys_rt_sigprocmask(
            2 /* SIG_SETMASK */, sigmask, &oldmask, mask_bytes);
        if (mrc < 0) return mrc;
        if (sys_signal_epoch() != epoch) {
            (void)silt_sys_rt_sigprocmask(
                2 /* SIG_SETMASK */, &oldmask, NULL, mask_bytes);
            return -EINTR;
        }
    }

    long ret = -ENOSYS;
    int drained_nonblock = 0;
    for (;;) {
        int16_t cand_fd[SILT_SYS_FD_MAX];
        int16_t cand_desc[SILT_SYS_FD_MAX];
        uint32_t cand_ev[SILT_SYS_FD_MAX];
        uint32_t cand_gen[SILT_SYS_FD_MAX];
        short cand_rev[SILT_SYS_FD_MAX];
        int16_t timer_fd[SILT_TIMER_MAX];
        short timer_ev[SILT_TIMER_MAX];
        nfds_t cand_n = 0;
        nfds_t timer_n = 0;
        uint32_t ws_h = NEVA_INVALID_HANDLE;

        silt_sys_lock(&g_event_lock);
        SiltEpollInst* inst = g_epolls[ep_handle - 1U];
        if (!inst || !inst->active) {
            silt_sys_unlock(&g_event_lock);
            ret = -EBADF;
            break;
        }
        if (inst->waitset_handle == NEVA_INVALID_HANDLE
            || inst->untracked_count > 0U
            || inst->active_count == 0U
            || inst->timerfd_count >= inst->active_count) {
            silt_sys_unlock(&g_event_lock);
            ret = -ENOSYS;
            break;
        }
        ws_h = inst->waitset_handle;
        for (uint16_t k = 0; k < inst->active_count; k++) {
            int i = (int)inst->active_fds[k];
            const SiltEpollEntry* e = &inst->entries[i];
            if (!e->in_use || e->oneshot_disabled || e->events == 0U) continue;
            if (e->is_timerfd && timer_n < SILT_TIMER_MAX) {
                timer_fd[timer_n] = (int16_t)e->fd;
                timer_ev[timer_n++] = epoll_to_poll_events(e->events);
            }
            if (e->need_check || e->is_timerfd) {
                cand_fd[cand_n] = (int16_t)e->fd;
                cand_desc[cand_n] = (int16_t)e->desc_idx;
                cand_ev[cand_n] = e->events;
                cand_gen[cand_n] = e->wake_gen;
                cand_n++;
            }
        }
        silt_sys_unlock(&g_event_lock);

        for (nfds_t i = 0; i < cand_n; i++) {
            int cfd = (int)cand_fd[i];
            int cur_desc = silt_sys_fd_desc_index(cfd);
            if (cur_desc < 0 || cur_desc != (int)cand_desc[i]) {
                cand_rev[i] = POLLNVAL;
                continue;
            }
            short pev = epoll_to_poll_events(cand_ev[i]);
            short rev = 0;
            (void)silt_sys_desc_poll_ready(cfd, pev, &rev, NULL);
            cand_rev[i] = rev;
        }

        int out = 0;
        if (cand_n > 0U) {
            silt_sys_lock(&g_event_lock);
            inst = g_epolls[ep_handle - 1U];
            if (inst && inst->active) {
                for (nfds_t i = 0; i < cand_n; i++) {
                    int sfd = (int)cand_fd[i];
                    SiltEpollEntry* e = &inst->entries[sfd];
                    if (!e->in_use || e->desc_idx != (int)cand_desc[i]
                        || e->oneshot_disabled) {
                        continue;
                    }
                    if ((cand_rev[i] & POLLNVAL) != 0) {
                        epoll_entry_remove_locked(inst, sfd);
                        continue;
                    }
                    uint32_t rev = poll_to_epoll_events(cand_rev[i]);
                    int is_et = (e->events & EPOLLET) != 0U;
                    if (rev != 0U) {
                        int should_deliver = !is_et || !e->et_suppressed
                            || ((rev & ~e->last_revents) != 0U);
                        if (!should_deliver) {
                            if (e->wake_gen == cand_gen[i]) e->need_check = 0U;
                            continue;
                        }
                        if (out < maxevents) {
                            events[out++] = (struct epoll_event){
                                .events = rev,
                                .data = e->data,
                            };
                            e->last_revents = rev;
                            if ((e->events & EPOLLONESHOT) != 0U) {
                                e->oneshot_disabled = 1U;
                                e->need_check = 0U;
                            } else if (is_et) {
                                // Edge-triggered: suppress further delivery
                                // until WaitSet notifies a new state edge or
                                // EPOLL_CTL_MOD re-arms this entry.
                                e->et_suppressed = 1U;
                                if (e->wake_gen == cand_gen[i]) e->need_check = 0U;
                            } else {
                                // Level-triggered: keep checking until drained.
                                e->need_check = 1U;
                            }
                        } else {
                            // Output truncated by maxevents: keep pending.
                            e->need_check = 1U;
                        }
                    } else if (e->wake_gen == cand_gen[i]) {
                        e->need_check = 0U;
                        e->et_suppressed = 0U;
                        e->last_revents = 0U;
                    }
                }
            }
            silt_sys_unlock(&g_event_lock);
        }

        if (out > 0) { ret = out; break; }
        if (sys_signal_epoch() != epoch) { ret = -EINTR; break; }

        uint64_t effective_deadline = NEVA_DEADLINE_INFINITE;
        uint32_t wait_flags = EVENT_WAIT_SIGNAL_EPOCH;
        if (timeout == 0) {
            if (drained_nonblock) { ret = 0; break; }
            drained_nonblock = 1;
            effective_deadline = 0ULL;
            wait_flags |= EVENT_WAIT_NONBLOCK;
        } else if (timeout > 0) {
            if (silt_sys_now_ns() >= deadline_ns) {
                if (drained_nonblock) { ret = 0; break; }
                drained_nonblock = 1;
                effective_deadline = 0ULL;
                wait_flags |= EVENT_WAIT_NONBLOCK;
            } else {
                effective_deadline = deadline_ns;
            }
        }
        if ((wait_flags & EVENT_WAIT_NONBLOCK) == 0U) {
            for (nfds_t i = 0; i < timer_n; i++) {
                collect_timerfd_deadline_depth(
                    (int)timer_fd[i], timer_ev[i], &effective_deadline, 0);
            }
        }

        NevaWaitSetReadyItem items[NEVA_WAITSET_MAX_ENTRIES];
        int64_t nready = sys_waitset_wait(
            ws_h, items, NEVA_WAITSET_MAX_ENTRIES,
            effective_deadline, wait_flags, epoch);
        if (nready == (int64_t)NEVA_STATUS_INTERRUPTED
            || sys_signal_epoch() != epoch) {
            ret = -EINTR;
            break;
        }
        if (nready == (int64_t)NEVA_STATUS_NOT_SUPPORTED
            || nready == (int64_t)NEVA_STATUS_BAD_HANDLE) {
            ret = -ENOSYS;
            break;
        }
        if (nready > 0) {
            uint64_t woke_lo = 0, woke_hi = 0;
            for (int64_t j = 0; j < nready; j++) {
                uint64_t key = items[j].key;
                if (key < 64ULL) woke_lo |= (1ULL << key);
                else if (key < 128ULL) woke_hi |= (1ULL << (key - 64ULL));
            }
            silt_sys_lock(&g_event_lock);
            inst = g_epolls[ep_handle - 1U];
            if (inst && inst->active) {
                uint32_t wgen = ++inst->wake_gen;
                for (uint16_t k = 0; k < inst->active_count; k++) {
                    SiltEpollEntry* e = &inst->entries[inst->active_fds[k]];
                    if (!e->in_use || e->oneshot_disabled || e->events == 0U) continue;
                    int hit = 0;
                    if (e->ws_slot >= 0) {
                        uint64_t w = (e->ws_slot < 64) ? woke_lo : woke_hi;
                        if (((w >> (unsigned int)(e->ws_slot & 63)) & 1ULL) != 0ULL) {
                            hit = 1;
                        }
                    }
                    if (!hit && e->ws_aux_slot >= 0) {
                        uint64_t w = (e->ws_aux_slot < 64) ? woke_lo : woke_hi;
                        if (((w >> (unsigned int)(e->ws_aux_slot & 63)) & 1ULL) != 0ULL) {
                            hit = 1;
                        }
                    }
                    if (hit) {
                        e->need_check = 1U;
                        e->et_suppressed = 0U;
                        e->wake_gen = wgen;
                    }
                }
            }
            silt_sys_unlock(&g_event_lock);
            continue;
        }
        if ((wait_flags & EVENT_WAIT_NONBLOCK) != 0U) {
            if (nready == (int64_t)NEVA_STATUS_WOULD_BLOCK || nready == 0) {
                ret = 0;
                break;
            }
            ret = -ENOSYS;
            break;
        }
        if (nready == (int64_t)NEVA_STATUS_TIMED_OUT) {
            if (timer_n > 0U) continue;
            if (timeout > 0 && silt_sys_now_ns() >= deadline_ns) {
                ret = 0;
                break;
            }
            continue;
        }
        if (nready < 0) {
            // Fall back to silt_sys_ppoll on any unexpected kernel wait error
            // rather than spinning indefinitely.
            ret = -ENOSYS;
            break;
        }
    }

    if (sigmask) {
        (void)silt_sys_rt_sigprocmask(
            2 /* SIG_SETMASK */, &oldmask, NULL, mask_bytes);
    }
    return ret;
}

long silt_sys_epoll_pwait(int epfd, struct epoll_event* events, int maxevents,
                          int timeout, const sigset_t* sigmask, size_t sigsetsize) {
    if (maxevents <= 0) return -EINVAL;
    if (!events) return -EFAULT;
    int edi = -1;
    SiltSysDesc* ed = silt_sys_fd_acquire(epfd, &edi, NULL);
    if (!ed) return -EBADF;
    if (ed->kind != SILT_SYS_EPOLL || ed->handle == 0 || ed->handle > SILT_EPOLL_MAX) {
        silt_sys_fd_release(edi);
        return -EINVAL;
    }
    uint32_t ep_handle = ed->handle;
    uint64_t deadline_ns = (timeout > 0)
        ? silt_sys_now_ns() + (uint64_t)timeout * 1000000ULL : 0ULL;

    // Fast path: persistent kernel NevaWaitSet O(1)-wake epoll (SILT-C13 / NV-H17).
    long ws_rc = epoll_pwait_waitset(
        ep_handle, events, maxevents, timeout, deadline_ns, sigmask, sigsetsize);
    if (ws_rc != -ENOSYS) {
        silt_sys_fd_release(edi);
        return ws_rc;
    }

    long ret = 0;
    for (;;) {
        int snap_fd[SILT_SYS_FD_MAX];
        int snap_desc[SILT_SYS_FD_MAX];
        uint32_t snap_ev[SILT_SYS_FD_MAX];
        nfds_t snap_n = 0;

        silt_sys_lock(&g_event_lock);
        SiltEpollInst* inst = g_epolls[ep_handle - 1U];
        if (!inst || !inst->active) {
            silt_sys_unlock(&g_event_lock);
            ret = -EBADF;
            break;
        }
        for (uint16_t k = 0; k < inst->active_count; k++) {
            int i = (int)inst->active_fds[k];
            if (!inst->entries[i].in_use || inst->entries[i].oneshot_disabled
                || inst->entries[i].events == 0) {
                continue;
            }
            snap_fd[snap_n] = inst->entries[i].fd;
            snap_desc[snap_n] = inst->entries[i].desc_idx;
            snap_ev[snap_n] = inst->entries[i].events;
            snap_n++;
        }
        silt_sys_unlock(&g_event_lock);

        struct pollfd pfds[SILT_SYS_FD_MAX];
        int entry_desc[SILT_SYS_FD_MAX];
        int stale_fd[SILT_SYS_FD_MAX];
        int stale_desc[SILT_SYS_FD_MAX];
        nfds_t count = 0;
        nfds_t stale_count = 0;
        int suppressed_et_count = 0;
        for (nfds_t i = 0; i < snap_n; i++) {
            int cur_desc = silt_sys_fd_desc_index(snap_fd[i]);
            if (cur_desc < 0 || cur_desc != snap_desc[i]) {
                stale_fd[stale_count] = snap_fd[i];
                stale_desc[stale_count++] = snap_desc[i];
                continue;
            }
            short pev = epoll_to_poll_events(snap_ev[i]);
            if ((snap_ev[i] & EPOLLET) != 0U) {
                silt_sys_lock(&g_event_lock);
                inst = g_epolls[ep_handle - 1U];
                uint8_t et_sup = (inst && inst->active
                    && inst->entries[snap_fd[i]].in_use
                    && inst->entries[snap_fd[i]].desc_idx == snap_desc[i])
                    ? inst->entries[snap_fd[i]].et_suppressed : 0U;
                uint32_t last_rev = (inst && inst->active)
                    ? inst->entries[snap_fd[i]].last_revents : 0U;
                silt_sys_unlock(&g_event_lock);
                if (et_sup) {
                    short probe_rev = 0;
                    (void)silt_sys_desc_poll_ready(snap_fd[i], pev, &probe_rev, NULL);
                    uint32_t cur_rev = poll_to_epoll_events(probe_rev);
                    if (cur_rev == 0U) {
                        // Level dropped back to 0: re-arm ET entry so next rise triggers.
                        silt_sys_lock(&g_event_lock);
                        inst = g_epolls[ep_handle - 1U];
                        if (inst && inst->active && inst->entries[snap_fd[i]].in_use
                            && inst->entries[snap_fd[i]].desc_idx == snap_desc[i]) {
                            inst->entries[snap_fd[i]].et_suppressed = 0U;
                            inst->entries[snap_fd[i]].last_revents = 0U;
                        }
                        silt_sys_unlock(&g_event_lock);
                    } else if ((cur_rev & ~last_rev) == 0U) {
                        // Level still asserted without any new event bit: omit from
                        // blocking ppoll so we don't busy-loop on unchanged ET level.
                        suppressed_et_count++;
                        continue;
                    }
                }
            }
            pfds[count] = (struct pollfd){ .fd = snap_fd[i], .events = pev };
            entry_desc[count++] = snap_desc[i];
        }

        if (stale_count > 0) {
            silt_sys_lock(&g_event_lock);
            inst = g_epolls[ep_handle - 1U];
            if (inst && inst->active) {
                for (nfds_t k = 0; k < stale_count; k++) {
                    int sfd = stale_fd[k];
                    SiltEpollEntry* e = &inst->entries[sfd];
                    if (e->in_use && e->desc_idx == stale_desc[k]) {
                        epoll_entry_remove_locked(inst, sfd);
                    }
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
            if (suppressed_et_count > 0 && rem > 2000000ULL) rem = 2000000ULL;
            ts.tv_sec = (time_t)(rem / 1000000000ULL);
            ts.tv_nsec = (long)(rem % 1000000000ULL);
            tsp = &ts;
        } else if (suppressed_et_count > 0) {
            ts.tv_sec = 0;
            ts.tv_nsec = 2000000L;
            tsp = &ts;
        }
        long rc = silt_sys_ppoll(pfds, count, tsp, sigmask, sigsetsize);
        if (rc < 0) {
            ret = rc;
            break;
        }
        if (rc == 0) {
            if (timeout == 0) {
                ret = 0;
                break;
            }
            if (timeout > 0 && silt_sys_now_ns() >= deadline_ns) {
                ret = 0;
                break;
            }
            if (suppressed_et_count > 0) continue;
            ret = 0;
            break;
        }

        int out = 0;
        silt_sys_lock(&g_event_lock);
        inst = g_epolls[ep_handle - 1U];
        if (inst && inst->active) {
            for (nfds_t i = 0; i < count; i++) {
                int sfd = pfds[i].fd;
                SiltEpollEntry* e = &inst->entries[sfd];
                if (!e->in_use || e->desc_idx != entry_desc[i]
                    || e->oneshot_disabled) {
                    continue;
                }
                if ((pfds[i].revents & POLLNVAL) != 0) {
                    epoll_entry_remove_locked(inst, sfd);
                    continue;
                }
                uint32_t rev = poll_to_epoll_events(pfds[i].revents);
                if (rev == 0U) {
                    e->et_suppressed = 0U;
                    e->last_revents = 0U;
                    continue;
                }
                if (out >= maxevents) continue;
                int is_et = (e->events & EPOLLET) != 0U;
                if (is_et && e->et_suppressed && (rev & ~e->last_revents) == 0U) {
                    continue;
                }
                events[out++] = (struct epoll_event){ .events = rev, .data = e->data };
                e->last_revents = rev;
                if ((e->events & EPOLLONESHOT) != 0U) {
                    e->oneshot_disabled = 1U;
                } else if (is_et) {
                    e->et_suppressed = 1U;
                }
            }
        }
        silt_sys_unlock(&g_event_lock);

        if (out > 0) {
            ret = out;
            break;
        }
        if (timeout == 0) {
            ret = 0;
            break;
        }
        if (timeout > 0 && silt_sys_now_ns() >= deadline_ns) {
            ret = 0;
            break;
        }
    }
    silt_sys_fd_release(edi);
    return ret;
}
