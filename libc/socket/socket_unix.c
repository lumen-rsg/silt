#include "socket_internal.h"
#include "../fd/fd_internal.h"

#include <sys/random.h>
#include <sys/un.h>

#define SILT_SCM_RIGHTS_MAX    16U
#define SILT_UNIX_BIND_MAX     64U
#define SILT_SCM_TAG_TWO_ITEMS (1ULL << 63)
#define SILT_SCM_TAG_CONT_KIND 0x7FULL

typedef struct {
    int active;
    uint32_t owner_pid;
    uint32_t handle;
    uint64_t lo;
    uint64_t hi;
} SiltUnixBindEntry;

static SiltUnixBindEntry g_unix_binds[SILT_UNIX_BIND_MAX];

static void record_bind_cookie(uint32_t handle, uint64_t lo, uint64_t hi) {
    uint32_t pid = (uint32_t)sys_getpid();
    for (uint32_t i = 0; i < SILT_UNIX_BIND_MAX; i++) {
        if (!g_unix_binds[i].active) {
            g_unix_binds[i] = (SiltUnixBindEntry){
                .active = 1, .owner_pid = pid, .handle = handle,
                .lo = lo, .hi = hi,
            };
            return;
        }
    }
}

void silt_unix_close_listener(SiltOpenDescription* desc) {
    if (!desc || !desc->handle) return;
    uint32_t pid = (uint32_t)sys_getpid();
    uint32_t ep = silt_tcpip_endpoint();
    for (uint32_t i = 0; i < SILT_UNIX_BIND_MAX; i++) {
        if (g_unix_binds[i].active && g_unix_binds[i].handle == desc->handle) {
            if (g_unix_binds[i].owner_pid == pid && ep != NEVA_INVALID_HANDLE) {
                (void)sys_ipc_call(
                    ep, TCPIP_RENDEZVOUS_UNREGISTER,
                    g_unix_binds[i].lo, g_unix_binds[i].hi, 0);
            }
            g_unix_binds[i] = (SiltUnixBindEntry){ 0 };
            break;
        }
    }
    (void)sys_handle_close(desc->handle);
}

static int parse_unix_addr(const void* addr_ptr, uint32_t addrlen,
                           char normalized[NEVA_FS_PATH_MAX + 1U]) {
    if (!addr_ptr) { errno = EFAULT; return -1; }
    if (addrlen < sizeof(sa_family_t) + 1U
        || addrlen > sizeof(struct sockaddr_un)) {
        errno = EINVAL;
        return -1;
    }
    const struct sockaddr_un* un = (const struct sockaddr_un*)addr_ptr;
    if (un->sun_family != AF_UNIX) { errno = EAFNOSUPPORT; return -1; }
    size_t max_len = addrlen - offsetof(struct sockaddr_un, sun_path);
    size_t len = 0;
    while (len < max_len && un->sun_path[len] != '\0') len++;
    if (len == 0 || un->sun_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    char raw[sizeof(un->sun_path) + 1U];
    for (size_t i = 0; i < len; ++i) {
        raw[i] = un->sun_path[i];
    }
    raw[len] = '\0';
    return silt_fd_normalize_path(raw, normalized);
}

int silt_unix_socket(int type) {
    int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (base_type != SOCK_STREAM) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    if (silt_fd_capacity(1) < 0) return -1;
    int status_flags = O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    int desc = silt_fd_description_alloc(
        SILT_DESCRIPTION_UNIX_UNBOUND, 0, 0, status_flags, NULL);
    if (desc < 0) return -1;
    int fd = silt_fd_alloc_from(desc, 0, fd_flags);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    return fd;
}

int silt_unix_bind(int sockfd, const void* addr, uint32_t addrlen) {
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (desc->kind != SILT_DESCRIPTION_UNIX_UNBOUND) {
        errno = EINVAL;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (parse_unix_addr(addr, addrlen, normalized) < 0) return -1;

    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    int mfd = open(normalized, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (mfd < 0) {
        if (errno == EEXIST) errno = EADDRINUSE;
        return -1;
    }

    uint64_t cookie[2] = { 0, 0 };
    if (getrandom(cookie, sizeof(cookie), 0) != (ssize_t)sizeof(cookie)
        || (cookie[0] == 0 && cookie[1] == 0)) {
        close(mfd);
        unlink(normalized);
        errno = EIO;
        return -1;
    }
    uint32_t listen_r = 0, listen_w = 0;
    if (sys_byte_stream_create(&listen_r, &listen_w) != NEVA_STATUS_OK) {
        close(mfd);
        unlink(normalized);
        errno = ENOMEM;
        return -1;
    }

    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_RENDEZVOUS_REGISTER, cookie[0], cookie[1], listen_w);
    (void)sys_handle_close(listen_w);
    if (rc != NEVA_STATUS_OK
        || write(mfd, cookie, sizeof(cookie)) != (ssize_t)sizeof(cookie)) {
        if (rc == NEVA_STATUS_OK) {
            (void)sys_ipc_call(
                ep, TCPIP_RENDEZVOUS_UNREGISTER, cookie[0], cookie[1], 0);
        }
        (void)sys_handle_close(listen_r);
        close(mfd);
        unlink(normalized);
        errno = EIO;
        return -1;
    }
    close(mfd);

    desc->kind = SILT_DESCRIPTION_UNIX_LISTEN;
    desc->handle = listen_r;
    desc->rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
    memcpy(desc->path, normalized, strlen(normalized) + 1U);
    record_bind_cookie(listen_r, cookie[0], cookie[1]);
    silt_fd_sync_cloexec((int)(desc - g_silt_descriptions));
    return 0;
}

int silt_unix_listen(int sockfd, int backlog) {
    (void)backlog;
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (desc->kind != SILT_DESCRIPTION_UNIX_LISTEN) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int wait_stream_change(uint32_t handle, uint64_t epoch) {
    int64_t ev = (int64_t)sys_rpc(
        handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
    if (ev <= 0 || ev > UINT32_MAX) {
        (void)sys_sleep(1);
        if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
        return 0;
    }
    int64_t q = (int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    if (q < 0 || ((uint64_t)q & (NEVA_BYTE_STREAM_READABLE
                                 | NEVA_BYTE_STREAM_HANDLE_READY
                                 | NEVA_BYTE_STREAM_PEER_CLOSED)) != 0) {
        (void)sys_handle_close((uint32_t)ev);
        return 0;
    }
    NevaStatus st = sys_event_wait_epoch(
        (uint32_t)ev, NEVA_DEADLINE_INFINITE, epoch);
    (void)sys_handle_close((uint32_t)ev);
    if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

int silt_unix_accept(int sockfd, void* addr, uint32_t* addrlen, int flags) {
    if ((flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != 0) {
        errno = EINVAL;
        return -1;
    }
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (desc->kind != SILT_DESCRIPTION_UNIX_LISTEN || !desc->handle) {
        errno = EINVAL;
        return -1;
    }
    if (silt_fd_capacity(1) < 0) return -1;

    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        uint8_t marker = 0;
        int64_t got = (int64_t)sys_rpc(
            desc->handle, BYTE_STREAM_RPC_READ,
            (uint64_t)(uintptr_t)&marker, 1);
        if (got == 1) {
            int64_t c2s_r = (int64_t)sys_rpc(
                desc->handle, BYTE_STREAM_RPC_RECV_HANDLE, 0, 0);
            int64_t s2c_w = c2s_r > 0 ? (int64_t)sys_rpc(
                desc->handle, BYTE_STREAM_RPC_RECV_HANDLE, 0, 0) : -1;
            if (c2s_r <= 0 || s2c_w <= 0) {
                if (c2s_r > 0) (void)sys_handle_close((uint32_t)c2s_r);
                if (s2c_w > 0) (void)sys_handle_close((uint32_t)s2c_w);
                errno = ECONNABORTED;
                return -1;
            }
            int st_flags = O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
            int fd_flags = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
            int child_desc = silt_fd_description_alloc(
                SILT_DESCRIPTION_SOCKETPAIR, (uint32_t)c2s_r,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
                st_flags, NULL);
            if (child_desc < 0) {
                (void)sys_handle_close((uint32_t)c2s_r);
                (void)sys_handle_close((uint32_t)s2c_w);
                return -1;
            }
            g_silt_descriptions[child_desc].aux_handle = (uint32_t)s2c_w;
            int fd = silt_fd_alloc_from(child_desc, 0, fd_flags);
            if (fd < 0) {
                silt_fd_release_description(child_desc);
                return -1;
            }
            silt_fd_sync_cloexec(child_desc);
            if (addr && addrlen) {
                struct sockaddr_un un;
                memset(&un, 0, sizeof(un));
                un.sun_family = AF_UNIX;
                socklen_t copy = *addrlen < sizeof(sa_family_t)
                    ? *addrlen : (socklen_t)sizeof(sa_family_t);
                if (copy > 0) memcpy(addr, &un, copy);
                *addrlen = sizeof(sa_family_t);
            }
            return fd;
        }
        if (got != NEVA_STATUS_WOULD_BLOCK) {
            errno = ECONNABORTED;
            return -1;
        }
        if (desc->status_flags & O_NONBLOCK) {
            errno = EAGAIN;
            return -1;
        }
        if (wait_stream_change(desc->handle, epoch) < 0) return -1;
    }
}

int silt_unix_connect(int sockfd, const void* addr, uint32_t addrlen) {
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (desc->kind != SILT_DESCRIPTION_UNIX_UNBOUND) {
        errno = EISCONN;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (parse_unix_addr(addr, addrlen, normalized) < 0) return -1;

    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    int mfd = open(normalized, O_RDONLY, 0);
    if (mfd < 0) return -1;
    uint64_t cookie[2] = { 0, 0 };
    ssize_t got = read(mfd, cookie, sizeof(cookie));
    close(mfd);
    if (got != (ssize_t)sizeof(cookie)) {
        errno = ECONNREFUSED;
        return -1;
    }

    uint32_t listen_w = NEVA_INVALID_HANDLE;
    int64_t rc = (int64_t)sys_ipc_call_handle(
        ep, TCPIP_RENDEZVOUS_LOOKUP, cookie[0], cookie[1], 0, &listen_w);
    if (rc != NEVA_STATUS_OK || !listen_w) {
        errno = ECONNREFUSED;
        return -1;
    }

    uint32_t c2s_r = 0, c2s_w = 0, s2c_r = 0, s2c_w = 0;
    if (sys_byte_stream_create(&c2s_r, &c2s_w) != NEVA_STATUS_OK
        || sys_byte_stream_create(&s2c_r, &s2c_w) != NEVA_STATUS_OK) {
        if (c2s_r) (void)sys_handle_close(c2s_r);
        if (c2s_w) (void)sys_handle_close(c2s_w);
        (void)sys_handle_close(listen_w);
        errno = ENOMEM;
        return -1;
    }

    uint8_t marker = 1U;
    int64_t h1 = (int64_t)sys_rpc(listen_w, BYTE_STREAM_RPC_SEND_HANDLE, c2s_r, 0);
    int64_t h2 = h1 == NEVA_STATUS_OK
        ? (int64_t)sys_rpc(listen_w, BYTE_STREAM_RPC_SEND_HANDLE, s2c_w, 0)
        : -1;
    int64_t b1 = h2 == NEVA_STATUS_OK
        ? (int64_t)sys_rpc(listen_w, BYTE_STREAM_RPC_WRITE,
                           (uint64_t)(uintptr_t)&marker, 1)
        : -1;
    (void)sys_handle_close(c2s_r);
    (void)sys_handle_close(s2c_w);
    (void)sys_handle_close(listen_w);
    if (b1 != 1) {
        (void)sys_handle_close(s2c_r);
        (void)sys_handle_close(c2s_w);
        errno = ECONNREFUSED;
        return -1;
    }

    desc->kind = SILT_DESCRIPTION_SOCKETPAIR;
    desc->handle = s2c_r;
    desc->aux_handle = c2s_w;
    desc->rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
    silt_fd_sync_cloexec((int)(desc - g_silt_descriptions));
    return 0;
}

static int is_passable_desc(const SiltOpenDescription* t) {
    if (!t || !t->handle) return 0;
    if ((t->kind == SILT_DESCRIPTION_SOCKETPAIR || t->kind == SILT_DESCRIPTION_EVENTFD)
        && !t->aux_handle) {
        return 0;
    }
    return t->kind == SILT_DESCRIPTION_SHM
        || t->kind == SILT_DESCRIPTION_FILE
        || t->kind == SILT_DESCRIPTION_PIPE_READ
        || t->kind == SILT_DESCRIPTION_PIPE_WRITE
        || t->kind == SILT_DESCRIPTION_SOCKETPAIR
        || t->kind == SILT_DESCRIPTION_EVENTFD;
}

static uint64_t pack_fd_tag(const SiltOpenDescription* target, uint64_t* out_tag2,
                            uint32_t* out_h2) {
    uint64_t kind = (uint64_t)(target->kind & 0x7FU);
    uint64_t st = (uint64_t)((uint32_t)target->status_flags & 0xFFFFU);
    uint64_t aux = target->aux_value & 0xFFFFFFFFFFULL;
    if (target->kind == SILT_DESCRIPTION_SOCKETPAIR
        || target->kind == SILT_DESCRIPTION_EVENTFD) {
        *out_tag2 = (SILT_SCM_TAG_CONT_KIND << 56);
        *out_h2 = target->aux_handle;
        return SILT_SCM_TAG_TWO_ITEMS | (kind << 56) | (st << 40) | aux;
    }
    *out_tag2 = 0;
    *out_h2 = 0;
    return (kind << 56) | (st << 40) | aux;
}

static int install_received_fd(uint32_t handle, uint64_t tag1, uint32_t h2,
                               uint64_t tag2, int cloexec) {
    SiltDescriptionKind kind = (SiltDescriptionKind)((tag1 >> 56) & 0x7FU);
    int raw_flags = (int)((tag1 >> 40) & 0xFFFFU);
    int acc = raw_flags & O_ACCMODE;
    if (acc != O_RDONLY && acc != O_WRONLY && acc != O_RDWR) {
        acc = O_RDONLY;
    }
    int status_flags = acc | (raw_flags & (O_NONBLOCK | O_APPEND));
    uint64_t aux = 0;
    int two_items = (tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0;
    if (two_items && ((tag2 >> 56) & 0x7FU) != SILT_SCM_TAG_CONT_KIND) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    if (kind != SILT_DESCRIPTION_SHM && kind != SILT_DESCRIPTION_FILE
        && kind != SILT_DESCRIPTION_PIPE_READ
        && kind != SILT_DESCRIPTION_PIPE_WRITE
        && kind != SILT_DESCRIPTION_SOCKETPAIR
        && kind != SILT_DESCRIPTION_EVENTFD) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    if ((kind == SILT_DESCRIPTION_SOCKETPAIR || kind == SILT_DESCRIPTION_EVENTFD)
        && (!two_items || !h2)) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    if (kind != SILT_DESCRIPTION_SOCKETPAIR && kind != SILT_DESCRIPTION_EVENTFD) {
        if (h2) {
            (void)sys_handle_close(h2);
            h2 = 0;
        }
    }

    uint32_t rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
    if (kind == SILT_DESCRIPTION_SHM) {
        // Never trust sender-supplied VMO size; query kernel VMO directly.
        NevaVmObjectInfoV1 info = { 0 };
        if ((NevaStatus)(int64_t)sys_rpc(
                handle, VM_OBJECT_RPC_QUERY,
                (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
            (void)sys_handle_close(handle);
            return -1;
        }
        aux = info.size_bytes;
        uint64_t sender_aux = tag1 & 0xFFFFFFFFFFULL;
        if (sender_aux > 0 && sender_aux <= info.size_bytes) {
            aux = sender_aux;
        }
        rights |= HANDLE_RIGHT_READ | HANDLE_RIGHT_INSPECT;
        if (acc == O_RDWR || acc == O_WRONLY) {
            rights |= HANDLE_RIGHT_WRITE;
        }
    } else if (kind == SILT_DESCRIPTION_SOCKETPAIR || kind == SILT_DESCRIPTION_EVENTFD) {
        rights |= HANDLE_RIGHT_READ;
        status_flags = O_RDWR | (status_flags & O_NONBLOCK);
    } else if (kind == SILT_DESCRIPTION_PIPE_READ) {
        rights |= HANDLE_RIGHT_READ;
        status_flags = O_RDONLY | (status_flags & O_NONBLOCK);
    } else if (kind == SILT_DESCRIPTION_PIPE_WRITE) {
        rights |= HANDLE_RIGHT_WRITE;
        status_flags = O_WRONLY | (status_flags & O_NONBLOCK);
    } else {
        // SILT_DESCRIPTION_FILE: validate capability via metadata query.
        NevaRemoteFileInfoV1 finfo = { 0 };
        if (silt_fd_query_file(handle, &finfo) < 0) {
            (void)sys_handle_close(handle);
            return -1;
        }
        if (acc != O_WRONLY) rights |= HANDLE_RIGHT_READ;
        if (acc != O_RDONLY) rights |= HANDLE_RIGHT_WRITE;
    }
    int desc = silt_fd_description_alloc(kind, handle, rights, status_flags, NULL);
    if (desc < 0) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    g_silt_descriptions[desc].aux_handle = h2;
    g_silt_descriptions[desc].aux_value = aux;
    int fd = silt_fd_alloc_from(desc, 0, cloexec ? FD_CLOEXEC : 0);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    silt_fd_sync_cloexec(desc);
    return fd;
}

ssize_t silt_unix_sendmsg(int sockfd, const void* msg_ptr, int flags) {
    const struct msghdr* msg = (const struct msghdr*)msg_ptr;
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (!msg) { errno = EFAULT; return -1; }
    if (desc->kind != SILT_DESCRIPTION_SOCKETPAIR || !desc->aux_handle) {
        errno = EPIPE;
        return -1;
    }

    int pass_fds[SILT_SCM_RIGHTS_MAX];
    size_t pass_count = 0;
    if (msg->msg_control && msg->msg_controllen >= sizeof(struct cmsghdr)) {
        const uint8_t* ctrl_start = (const uint8_t*)msg->msg_control;
        const uint8_t* ctrl_end = ctrl_start + msg->msg_controllen;
        for (const struct cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
             cmsg != NULL;
             cmsg = CMSG_NXTHDR((struct msghdr*)msg, (struct cmsghdr*)cmsg)) {
            const uint8_t* cmsg_base = (const uint8_t*)cmsg;
            if (cmsg_base < ctrl_start
                || (size_t)(ctrl_end - cmsg_base) < sizeof(struct cmsghdr)
                || cmsg->cmsg_len < CMSG_LEN(0)
                || cmsg->cmsg_len > (size_t)(ctrl_end - cmsg_base)) {
                errno = EINVAL;
                return -1;
            }
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
                size_t count = data_len / sizeof(int);
                if ((data_len % sizeof(int)) != 0
                    || count > SILT_SCM_RIGHTS_MAX - pass_count) {
                    errno = EINVAL;
                    return -1;
                }
                memcpy(pass_fds + pass_count, CMSG_DATA(cmsg), data_len);
                for (size_t i = 0; i < count; i++) {
                    SiltOpenDescription* t = silt_fd_get(pass_fds[pass_count + i]);
                    if (!is_passable_desc(t)) {
                        errno = EBADF;
                        return -1;
                    }
                }
                pass_count += count;
            }
        }
    }

    size_t total_iov_len = 0;
    if (msg->msg_iovlen > 0) {
        if (!msg->msg_iov) { errno = EFAULT; return -1; }
        for (int i = 0; i < msg->msg_iovlen; i++) {
            total_iov_len += msg->msg_iov[i].iov_len;
        }
    }
    uint32_t handle_rpc = total_iov_len > 0
        ? BYTE_STREAM_RPC_STAGE_HANDLE : BYTE_STREAM_RPC_SEND_HANDLE;
    for (size_t i = 0; i < pass_count; i++) {
        SiltOpenDescription* t = silt_fd_get(pass_fds[i]);
        uint64_t tag2 = 0;
        uint32_t h2 = 0;
        uint64_t tag1 = pack_fd_tag(t, &tag2, &h2);
        int64_t rc = (int64_t)sys_rpc(
            desc->aux_handle, handle_rpc, t->handle, tag1);
        if (rc != NEVA_STATUS_OK) {
            if (handle_rpc == BYTE_STREAM_RPC_STAGE_HANDLE) {
                (void)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
            }
            if (rc == NEVA_STATUS_PEER_CLOSED && (flags & MSG_NOSIGNAL) == 0) {
                (void)raise(SIGPIPE);
            }
            errno = rc == NEVA_STATUS_PEER_CLOSED ? EPIPE
                : rc == NEVA_STATUS_WOULD_BLOCK ? EAGAIN : EINVAL;
            return -1;
        }
        if ((tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0) {
            rc = (int64_t)sys_rpc(
                desc->aux_handle, handle_rpc, h2, tag2);
            if (rc != NEVA_STATUS_OK) {
                if (handle_rpc == BYTE_STREAM_RPC_STAGE_HANDLE) {
                    (void)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
                }
                if (rc == NEVA_STATUS_PEER_CLOSED && (flags & MSG_NOSIGNAL) == 0) {
                    (void)raise(SIGPIPE);
                }
                errno = rc == NEVA_STATUS_PEER_CLOSED ? EPIPE
                    : rc == NEVA_STATUS_WOULD_BLOCK ? EAGAIN : EINVAL;
                return -1;
            }
        }
    }
    if (total_iov_len == 0) return 0;

    ssize_t total = 0;
    int st_flags = desc->status_flags
        | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    for (int i = 0; i < msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        ssize_t n = silt_fd_stream_io(
            desc->aux_handle, st_flags,
            msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len, 1);
        if (n < 0) {
            if (total > 0) return total;
            int saved = errno;
            if (pass_count > 0) {
                (void)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
            }
            errno = saved;
            return -1;
        }
        total += n;
        if ((size_t)n < msg->msg_iov[i].iov_len) break;
    }
    if (total <= 0 && pass_count > 0) {
        (void)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
    }
    return total;
}

ssize_t silt_unix_recvmsg(int sockfd, void* msg_ptr, int flags) {
    struct msghdr* msg = (struct msghdr*)msg_ptr;
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (!msg) { errno = EFAULT; return -1; }
    msg->msg_flags = 0;
    if (desc->kind != SILT_DESCRIPTION_SOCKETPAIR || !desc->handle) {
        errno = ENOTCONN;
        return -1;
    }

    ssize_t total = 0;
    int st_flags = desc->status_flags
        | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    for (int i = 0; i < msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        int io_flags = total > 0 ? (st_flags | O_NONBLOCK) : st_flags;
        ssize_t n = silt_fd_stream_io(
            desc->handle, io_flags,
            msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len, 0);
        if (n < 0) {
            if (total > 0) break;
            return -1;
        }
        total += n;
        if (n == 0 || (size_t)n < msg->msg_iov[i].iov_len) break;
        int64_t mid_q = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
        if (mid_q >= 0
            && ((uint64_t)mid_q & NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY) != 0) {
            break;
        }
    }

    int64_t q = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    if (q >= 0 && ((uint64_t)q & NEVA_BYTE_STREAM_HANDLE_READY) != 0) {
        int recvd[SILT_SCM_RIGHTS_MAX];
        size_t rcount = 0;
        size_t max_fds = 0;
        if (msg->msg_control && msg->msg_controllen >= CMSG_LEN(0)) {
            max_fds = (msg->msg_controllen - CMSG_LEN(0)) / sizeof(int);
            if (max_fds > SILT_SCM_RIGHTS_MAX) max_fds = SILT_SCM_RIGHTS_MAX;
        }
        while (rcount < SILT_SCM_RIGHTS_MAX) {
            uint64_t tag1 = 0;
            int64_t h1 = (int64_t)sys_rpc(
                desc->handle, BYTE_STREAM_RPC_RECV_HANDLE,
                (uint64_t)(uintptr_t)&tag1, 0);
            if (h1 <= 0) break;
            uint32_t h2 = 0;
            uint64_t tag2 = 0;
            if ((tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0) {
                int64_t r2 = (int64_t)sys_rpc(
                    desc->handle, BYTE_STREAM_RPC_RECV_HANDLE,
                    (uint64_t)(uintptr_t)&tag2, 0);
                if (r2 <= 0) {
                    (void)sys_handle_close((uint32_t)h1);
                    break;
                }
                h2 = (uint32_t)r2;
            }
            if (rcount >= max_fds) {
                (void)sys_handle_close((uint32_t)h1);
                if (h2) (void)sys_handle_close(h2);
                msg->msg_flags |= MSG_CTRUNC;
                continue;
            }
            int new_fd = install_received_fd(
                (uint32_t)h1, tag1, h2, tag2, (flags & MSG_CMSG_CLOEXEC) != 0);
            if (new_fd >= 0) recvd[rcount++] = new_fd;
        }
        if (rcount > 0) {
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(rcount * sizeof(int));
            memcpy(CMSG_DATA(cmsg), recvd, rcount * sizeof(int));
            msg->msg_controllen = (socklen_t)CMSG_SPACE(rcount * sizeof(int));
        } else {
            msg->msg_controllen = 0;
        }
    } else if (msg->msg_control) {
        msg->msg_controllen = 0;
    }
    return total;
}
