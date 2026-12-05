#include "fd/fd_internal.h"
#include "libneva.h"
#include "silt_internal.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/select.h>
#include <time.h>

#define SILT_POLL_MAX_FDS     1024U
#define SILT_POLL_EVENT_CAP   32U
#define SILT_POLL_SLICE_NS    2000000ULL

static uint64_t poll_now_ns(void) {
    NevaStartupHandleV1 system;
    if (neva_startup_find("system", &system) != NEVA_STATUS_OK) return 0;
    return sys_rpc(system.handle, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static void close_events(uint32_t* handles, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (handles[i]) (void)sys_handle_close(handles[i]);
    }
}

static int scan_poll_fds(struct pollfd* fds, nfds_t nfds,
                         int* waitable_indices, size_t* waitable_count_out) {
    int ready = 0;
    size_t waitable = 0;
    for (nfds_t i = 0; i < nfds; i++) {
        fds[i].revents = 0;
        if (fds[i].fd < 0) continue;
        int is_waitable = 0;
        short revents = 0;
        (void)silt_descriptor_poll_ready(
            fds[i].fd, fds[i].events, &revents, &is_waitable);
        fds[i].revents = revents;
        if (revents != 0) {
            ready++;
        } else if (is_waitable && waitable < SILT_POLL_EVENT_CAP) {
            waitable_indices[waitable++] = (int)i;
        }
    }
    *waitable_count_out = waitable;
    return ready;
}

int poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    if (!fds && nfds > 0) {
        errno = EFAULT;
        return -1;
    }
    if (nfds > SILT_POLL_MAX_FDS) {
        errno = EINVAL;
        return -1;
    }

    uint64_t deadline = NEVA_DEADLINE_INFINITE;
    if (timeout == 0) {
        deadline = 0;
    } else if (timeout > 0) {
        uint64_t now = poll_now_ns();
        uint64_t delta = (uint64_t)timeout * 1000000ULL;
        deadline = (now > UINT64_MAX - delta) ? UINT64_MAX : (now + delta);
    }

    uint64_t epoch = sys_signal_epoch();
    int waitable_indices[SILT_POLL_EVENT_CAP];
    uint32_t events[SILT_POLL_EVENT_CAP];

    for (;;) {
        size_t waitable_count = 0;
        int ready = scan_poll_fds(fds, nfds, waitable_indices, &waitable_count);
        if (ready > 0 || timeout == 0) return ready;

        uint64_t now = poll_now_ns();
        if (deadline != NEVA_DEADLINE_INFINITE && now >= deadline) return 0;
        if (sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }

        if (waitable_count == 0) {
            uint64_t rem_ms = 5;
            if (deadline != NEVA_DEADLINE_INFINITE) {
                uint64_t rem_ns = deadline - now;
                rem_ms = (rem_ns + 999999ULL) / 1000000ULL;
                if (rem_ms > 5) rem_ms = 5;
                if (rem_ms == 0) rem_ms = 1;
            }
            (void)sys_sleep(rem_ms);
            continue;
        }

        size_t event_count = 0;
        for (size_t i = 0; i < waitable_count; i++) {
            uint32_t ev = silt_descriptor_dup_wait_event(
                fds[waitable_indices[i]].fd, fds[waitable_indices[i]].events);
            if (ev) events[event_count++] = ev;
        }

        // Re-check readiness AFTER snapshotting one-shot events so a transition
        // right before dup cannot be missed.
        size_t dummy_waitable = 0;
        ready = scan_poll_fds(fds, nfds, waitable_indices, &dummy_waitable);
        if (ready > 0) {
            close_events(events, event_count);
            return ready;
        }
        if (sys_signal_epoch() != epoch) {
            close_events(events, event_count);
            errno = EINTR;
            return -1;
        }

        uint64_t effective_deadline = deadline;
        for (size_t i = 0; i < waitable_count; i++) {
            int idx = waitable_indices[i];
            if ((fds[idx].events & POLLIN) == 0) continue;
            uint64_t tdl = silt_timerfd_next_deadline_ns(fds[idx].fd);
            if (tdl != 0 && (effective_deadline == NEVA_DEADLINE_INFINITE || tdl < effective_deadline)) {
                effective_deadline = tdl;
            }
        }

        if (event_count == 0) {
            uint64_t rem_ms = 5;
            if (effective_deadline != NEVA_DEADLINE_INFINITE) {
                uint64_t rem_ns = (effective_deadline > now) ? (effective_deadline - now) : 0;
                rem_ms = (rem_ns + 999999ULL) / 1000000ULL;
                if (rem_ms > 5) rem_ms = 5;
                if (rem_ms == 0) rem_ms = 1;
            }
            (void)sys_sleep(rem_ms);
            continue;
        }

        NevaStatus status = NEVA_STATUS_WOULD_BLOCK;
        if (event_count == 1) {
            status = sys_event_wait_epoch(events[0], effective_deadline, epoch);
        } else {
            for (size_t i = 1; i < event_count; i++) {
                NevaStatus peek = sys_event_wait(
                    events[i], 0, EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK);
                if (peek != NEVA_STATUS_WOULD_BLOCK) {
                    status = peek;
                    break;
                }
            }
            if (status == NEVA_STATUS_WOULD_BLOCK) {
                uint64_t slice = now + SILT_POLL_SLICE_NS;
                if (effective_deadline != NEVA_DEADLINE_INFINITE && effective_deadline < slice) {
                    slice = effective_deadline;
                }
                status = sys_event_wait_epoch(events[0], slice, epoch);
            }
        }
        close_events(events, event_count);

        if (status == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }
        if (status == NEVA_STATUS_TIMED_OUT && deadline != NEVA_DEADLINE_INFINITE
            && poll_now_ns() >= deadline) {
            return scan_poll_fds(fds, nfds, waitable_indices, &dummy_waitable);
        }
    }
}

int select(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds,
           struct timeval* timeout) {
    if (nfds < 0 || nfds > FD_SETSIZE) {
        errno = EINVAL;
        return -1;
    }

    int timeout_ms = -1;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0
            || timeout->tv_usec >= 1000000L) {
            errno = EINVAL;
            return -1;
        }
        if (timeout->tv_sec == 0 && timeout->tv_usec == 0) {
            timeout_ms = 0;
        } else {
            int64_t ms = (int64_t)timeout->tv_sec * 1000LL
                       + ((int64_t)timeout->tv_usec + 999LL) / 1000LL;
            timeout_ms = ms > 0x7FFFFFFFLL ? 0x7FFFFFFF : (int)ms;
        }
    }

    struct pollfd pfds[FD_SETSIZE];
    nfds_t pfd_count = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (readfds && FD_ISSET(fd, readfds)) ev |= POLLIN;
        if (writefds && FD_ISSET(fd, writefds)) ev |= POLLOUT;
        if (exceptfds && FD_ISSET(fd, exceptfds)) ev |= POLLPRI;
        if (ev) {
            pfds[pfd_count].fd = fd;
            pfds[pfd_count].events = ev;
            pfds[pfd_count].revents = 0;
            pfd_count++;
        }
    }

    int rc = poll(pfds, pfd_count, timeout_ms);
    if (rc < 0) return -1;

    for (nfds_t i = 0; i < pfd_count; i++) {
        if (pfds[i].revents & POLLNVAL) {
            errno = EBADF;
            return -1;
        }
    }

    if (readfds) FD_ZERO(readfds);
    if (writefds) FD_ZERO(writefds);
    if (exceptfds) FD_ZERO(exceptfds);

    int total_bits = 0;
    for (nfds_t i = 0; i < pfd_count; i++) {
        short rev = pfds[i].revents;
        int fd = pfds[i].fd;
        if (readfds && (rev & (POLLIN | POLLHUP | POLLERR))) {
            FD_SET(fd, readfds);
            total_bits++;
        }
        if (writefds && (rev & (POLLOUT | POLLERR))) {
            FD_SET(fd, writefds);
            total_bits++;
        }
        if (exceptfds && (rev & POLLPRI)) {
            FD_SET(fd, exceptfds);
            total_bits++;
        }
    }
    return total_bits;
}

int pselect(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds,
            const struct timespec* timeout, const sigset_t* sigmask) {
    struct timeval tv;
    struct timeval* tv_ptr = NULL;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0
            || timeout->tv_nsec >= 1000000000L) {
            errno = EINVAL;
            return -1;
        }
        tv.tv_sec = timeout->tv_sec;
        tv.tv_usec = (suseconds_t)((timeout->tv_nsec + 999L) / 1000L);
        if (tv.tv_usec >= 1000000L) {
            tv.tv_sec++;
            tv.tv_usec -= 1000000L;
        }
        tv_ptr = &tv;
    }

    sigset_t oldmask;
    uint64_t epoch_before = sys_signal_epoch();
    if (sigmask && sigprocmask(SIG_SETMASK, sigmask, &oldmask) < 0) {
        return -1;
    }
    int rc;
    int saved_errno;
    if (sigmask && sys_signal_epoch() != epoch_before) {
        rc = -1;
        saved_errno = EINTR;
    } else {
        rc = select(nfds, readfds, writefds, exceptfds, tv_ptr);
        saved_errno = errno;
    }
    if (sigmask) (void)sigprocmask(SIG_SETMASK, &oldmask, NULL);
    errno = saved_errno;
    return rc;
}
