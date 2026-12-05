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

int epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout) {
    SiltEpollInstance* inst = get_epoll(epfd);
    if (!inst) return -1;
    if (!events || maxevents <= 0) { errno = EINVAL; return -1; }

    struct pollfd pfds[SILT_DESCRIPTOR_MAX];
    int entry_idx[SILT_DESCRIPTOR_MAX];
    nfds_t nfds = 0;
    for (int i = 0; i < SILT_DESCRIPTOR_MAX; i++) {
        if (!inst->entries[i].in_use || inst->entries[i].events == 0) continue;
        pfds[nfds] = (struct pollfd){
            .fd = inst->entries[i].fd,
            .events = epoll_to_poll(inst->entries[i].events),
            .revents = 0,
        };
        entry_idx[nfds] = i;
        nfds++;
    }

    int rc = poll(pfds, nfds, timeout);
    if (rc <= 0) return rc;

    int out = 0;
    for (nfds_t i = 0; i < nfds && out < maxevents; i++) {
        uint32_t rev = poll_to_epoll(pfds[i].revents);
        if (rev == 0) continue;
        SiltEpollEntry* ent = &inst->entries[entry_idx[i]];
        if ((ent->events & EPOLLET) != 0 && (rev & ~ent->last_ready) == 0) {
            continue;
        }
        ent->last_ready = rev;
        events[out++] = (struct epoll_event){
            .events = rev,
            .data = ent->data,
        };
        if ((ent->events & EPOLLONESHOT) != 0) ent->events = 0;
    }
    return out;
}

int epoll_pwait(int epfd, struct epoll_event* events, int maxevents,
                int timeout, const void* sigmask) {
    (void)sigmask;
    return epoll_wait(epfd, events, maxevents, timeout);
}
