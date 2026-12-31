#include "../fd/fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>

#define SILT_EPOLL_MAX 16U

typedef struct {
    int in_use;
    int fd;
    uint32_t events;
    epoll_data_t data;
    uint32_t last_ready;
} SiltEpollEntry;

typedef struct {
    int active;
    SiltEpollEntry entries[SILT_DESCRIPTOR_MAX];
} SiltEpollInstance;

static SiltEpollInstance g_epolls[SILT_EPOLL_MAX];

int epoll_create(int size) {
    if (size <= 0) { errno = EINVAL; return -1; }
    return epoll_create1(0);
}

int epoll_create1(int flags) {
    if ((flags & ~EPOLL_CLOEXEC) != 0) { errno = EINVAL; return -1; }
    if (silt_fd_capacity(1) < 0) return -1;

    int slot = -1;
    for (uint32_t i = 0; i < SILT_EPOLL_MAX; i++) {
        if (!g_epolls[i].active) {
            g_epolls[i] = (SiltEpollInstance){ .active = 1 };
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) { errno = EMFILE; return -1; }

    int desc = silt_fd_description_alloc(
        SILT_DESCRIPTION_EPOLL, (uint32_t)(slot + 1), 0, O_RDONLY, NULL);
    if (desc < 0) {
        g_epolls[slot] = (SiltEpollInstance){ 0 };
        return -1;
    }
    int fd = silt_fd_alloc_from(
        desc, 0, (flags & EPOLL_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    return fd;
}

void silt_epoll_release(uint32_t handle) {
    if (handle >= 1U && handle <= SILT_EPOLL_MAX) {
        g_epolls[handle - 1U] = (SiltEpollInstance){ 0 };
    }
}

static SiltEpollInstance* get_epoll(int epfd) {
    SiltOpenDescription* desc = silt_fd_get(epfd);
    if (!desc) return NULL;
    if (desc->kind != SILT_DESCRIPTION_EPOLL || desc->handle == 0
        || desc->handle > SILT_EPOLL_MAX) {
        errno = EINVAL;
        return NULL;
    }
    return &g_epolls[desc->handle - 1U];
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event* event) {
    SiltEpollInstance* inst = get_epoll(epfd);
    if (!inst) return -1;
    if (fd == epfd || !silt_fd_get(fd)) {
        if (fd == epfd) errno = EINVAL;
        return -1;
    }

    int found = -1;
    int free_idx = -1;
    for (int i = 0; i < SILT_DESCRIPTOR_MAX; i++) {
        if (inst->entries[i].in_use && inst->entries[i].fd == fd) {
            found = i;
            break;
        }
        if (!inst->entries[i].in_use && free_idx < 0) free_idx = i;
    }

    if (op == EPOLL_CTL_ADD) {
        if (!event) { errno = EFAULT; return -1; }
        if (found >= 0) { errno = EEXIST; return -1; }
        if (free_idx < 0) { errno = ENOMEM; return -1; }
        inst->entries[free_idx] = (SiltEpollEntry){
            .in_use = 1,
            .fd = fd,
            .events = event->events,
            .data = event->data,
            .last_ready = 0,
        };
        return 0;
    }
    if (op == EPOLL_CTL_MOD) {
        if (!event) { errno = EFAULT; return -1; }
        if (found < 0) { errno = ENOENT; return -1; }
        inst->entries[found].events = event->events;
        inst->entries[found].data = event->data;
        inst->entries[found].last_ready = 0;
        return 0;
    }
    if (op == EPOLL_CTL_DEL) {
        if (found < 0) { errno = ENOENT; return -1; }
        inst->entries[found] = (SiltEpollEntry){ 0 };
        return 0;
    }
    errno = EINVAL;
    return -1;
}

static short epoll_to_poll(uint32_t ev) {
    short p = 0;
    if (ev & EPOLLIN)  p |= POLLIN;
    if (ev & EPOLLOUT) p |= POLLOUT;
    if (ev & EPOLLPRI) p |= POLLPRI;
    return p;
}

static uint32_t poll_to_epoll(short rev) {
    uint32_t ev = 0;
    if (rev & (POLLIN | POLLRDNORM))  ev |= EPOLLIN;
    if (rev & (POLLOUT | POLLWRNORM)) ev |= EPOLLOUT;
    if (rev & POLLPRI) ev |= EPOLLPRI;
    if (rev & POLLERR) ev |= EPOLLERR;
    if (rev & POLLHUP) ev |= EPOLLHUP;
    return ev;
}

static void epoll_close_events(uint32_t* handles, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (handles[i]) (void)sys_handle_close(handles[i]);
    }
}

static int epoll_scan(SiltEpollInstance* inst, struct epoll_event* events,
                      int maxevents, int* wait_entries, size_t* wait_count_out) {
    int out = 0;
    size_t wcount = 0;
    for (int i = 0; i < SILT_DESCRIPTOR_MAX; i++) {
        SiltEpollEntry* ent = &inst->entries[i];
        if (!ent->in_use || ent->events == 0) continue;
        short want = epoll_to_poll(ent->events);
        short revents = 0;
        int waitable = 0;
        (void)silt_descriptor_poll_ready(ent->fd, want, &revents, &waitable);
        uint32_t rev = poll_to_epoll(revents);
        if (ent->events & EPOLLET) {
            // Clear edge-triggered bits that transitioned back to unready.
            ent->last_ready &= rev;
            uint32_t edge = rev & ~ent->last_ready;
            if (edge != 0 && out < maxevents) {
                ent->last_ready = rev;
                events[out++] = (struct epoll_event){
                    .events = rev,
                    .data = ent->data,
                };
                if ((ent->events & EPOLLONESHOT) != 0) ent->events = 0;
            } else if ((waitable || rev != 0) && wcount < NEVA_EVENT_WAIT_ANY_MAX) {
                wait_entries[wcount++] = i;
            }
        } else {
            if (rev != 0 && out < maxevents) {
                ent->last_ready = rev;
                events[out++] = (struct epoll_event){
                    .events = rev,
                    .data = ent->data,
                };
                if ((ent->events & EPOLLONESHOT) != 0) ent->events = 0;
            } else if (rev == 0 && waitable && wcount < NEVA_EVENT_WAIT_ANY_MAX) {
                wait_entries[wcount++] = i;
            }
        }
    }
    *wait_count_out = wcount;
    return out;
}

int epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout) {
    SiltEpollInstance* inst = get_epoll(epfd);
    if (!inst) return -1;
    if (!events || maxevents <= 0) { errno = EINVAL; return -1; }

    uint64_t deadline = NEVA_DEADLINE_INFINITE;
    if (timeout == 0) {
        deadline = 0;
    } else if (timeout > 0) {
        uint64_t now = silt_monotonic_ns();
        uint64_t delta = (uint64_t)timeout * 1000000ULL;
        deadline = (now > UINT64_MAX - delta) ? UINT64_MAX : (now + delta);
    }

    uint64_t epoch = sys_signal_epoch();
    int wait_entries[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t ev_handles[NEVA_EVENT_WAIT_ANY_MAX];

    for (;;) {
        size_t wait_count = 0;
        int ready = epoll_scan(inst, events, maxevents, wait_entries, &wait_count);
        if (ready > 0 || timeout == 0) return ready;

        uint64_t now = silt_monotonic_ns();
        if (deadline != NEVA_DEADLINE_INFINITE && now >= deadline) return 0;
        if (sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }

        size_t ev_count = 0;
        size_t non_timer_wait = 0;
        uint64_t effective_deadline = deadline;
        for (size_t i = 0; i < wait_count; i++) {
            SiltEpollEntry* ent = &inst->entries[wait_entries[i]];
            short want = epoll_to_poll(ent->events);
            uint32_t ev = silt_descriptor_dup_wait_event(ent->fd, want);
            if (ev) ev_handles[ev_count++] = ev;
            uint64_t tdl = 0;
            if ((want & POLLIN) != 0) {
                tdl = silt_timerfd_next_deadline_ns(ent->fd);
                if (tdl != 0 && tdl != UINT64_MAX
                    && (effective_deadline == NEVA_DEADLINE_INFINITE
                        || tdl < effective_deadline)) {
                    effective_deadline = tdl;
                }
            }
            if (!ev && (tdl == 0 || tdl == UINT64_MAX)) non_timer_wait++;
        }

        // Re-check readiness after snapshotting wait events so transitions
        // immediately before dup cannot be missed.
        size_t dummy_wait = 0;
        ready = epoll_scan(inst, events, maxevents, wait_entries, &dummy_wait);
        if (ready > 0) {
            epoll_close_events(ev_handles, ev_count);
            return ready;
        }
        if (sys_signal_epoch() != epoch) {
            epoll_close_events(ev_handles, ev_count);
            errno = EINTR;
            return -1;
        }

        if (ev_count == 0) {
            if (non_timer_wait == 0 && effective_deadline != NEVA_DEADLINE_INFINITE) {
                if (silt_sleep_until_ns(effective_deadline, epoch) < 0) {
                    errno = EINTR;
                    return -1;
                }
                continue;
            }
            uint64_t rem_ms = 5;
            if (effective_deadline != NEVA_DEADLINE_INFINITE) {
                uint64_t rem_ns = effective_deadline > now
                    ? (effective_deadline - now) : 0;
                rem_ms = (rem_ns + 999999ULL) / 1000000ULL;
                if (rem_ms > 5) rem_ms = 5;
                if (rem_ms == 0) rem_ms = 1;
            }
            (void)sys_sleep(rem_ms);
            continue;
        }

        // Always use sys_event_wait_any_epoch even for ev_count == 1 so
        // persistent max=1 TCPIP_DUP_EVENT wakeups broadcast cleanly (#181).
        NevaStatus status = sys_event_wait_any_epoch(
            ev_handles, (uint32_t)ev_count, effective_deadline, epoch);
        epoll_close_events(ev_handles, ev_count);

        if (status == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }
        if (status == NEVA_STATUS_TIMED_OUT && deadline != NEVA_DEADLINE_INFINITE
            && silt_monotonic_ns() >= deadline) {
            return epoll_scan(inst, events, maxevents, wait_entries, &dummy_wait);
        }
    }
}

int epoll_pwait(int epfd, struct epoll_event* events, int maxevents,
                int timeout, const void* sigmask) {
    (void)sigmask;
    return epoll_wait(epfd, events, maxevents, timeout);
}
