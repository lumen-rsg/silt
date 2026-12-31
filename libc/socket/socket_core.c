#include "socket_internal.h"
#include "../fd/fd_internal.h"

static uint32_t g_tcpip_ep = NEVA_INVALID_HANDLE;
static uint32_t g_tcpip_wait_event = NEVA_INVALID_HANDLE;

void silt_socket_after_fork_child(void) {
    if (g_tcpip_wait_event != NEVA_INVALID_HANDLE) {
        (void)sys_handle_close(g_tcpip_wait_event);
        g_tcpip_wait_event = NEVA_INVALID_HANDLE;
    }
}

uint32_t silt_tcpip_endpoint(void) {
    if (g_tcpip_ep != NEVA_INVALID_HANDLE) return g_tcpip_ep;
    NevaStartupHandleV1 record;
    if (neva_startup_find("tcpip", &record) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult resolved = sys_service_call(
        record.handle, SERVICE_ACTIVATION_RPC_RESOLVE, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) {
        return NEVA_INVALID_HANDLE;
    }
    (void)sys_handle_set_flags(resolved.handle, HANDLE_FLAG_CLOEXEC);
    g_tcpip_ep = resolved.handle;
    return g_tcpip_ep;
}

int silt_tcpip_errno(int64_t status) {
    switch (status) {
    case NEVA_STATUS_INVALID_ARGUMENT: return EINVAL;
    case NEVA_STATUS_NO_MEMORY:
    case NEVA_STATUS_LIMIT_REACHED:    return ENOMEM;
    case NEVA_STATUS_BAD_HANDLE:       return EBADF;
    case NEVA_STATUS_ACCESS_DENIED:    return ECONNREFUSED;
    case NEVA_STATUS_ALREADY_EXISTS:   return EADDRINUSE;
    case NEVA_STATUS_NOT_FOUND:        return ENOTCONN;
    case NEVA_STATUS_WOULD_BLOCK:      return EAGAIN;
    case NEVA_STATUS_TIMED_OUT:        return ETIMEDOUT;
    case NEVA_STATUS_NOT_SUPPORTED:    return EOPNOTSUPP;
    case NEVA_STATUS_PEER_CLOSED:      return ECONNRESET;
    case NEVA_STATUS_BAD_STATE:        return ENOTCONN;
    default:                           return EIO;
    }
}

uint64_t silt_socket_now_ns(void) {
    return silt_monotonic_ns();
}

static uint32_t silt_tcpip_wait_event_cached(uint32_t ep) {
    if (g_tcpip_wait_event != NEVA_INVALID_HANDLE) return g_tcpip_wait_event;
    uint32_t ev = 0;
    uint64_t r = sys_ipc_call_handle(ep, TCPIP_DUP_EVENT, 0, 0, 0, &ev);
    if ((int64_t)r == 0 && ev) {
        (void)sys_handle_set_flags(ev, HANDLE_FLAG_CLOEXEC);
        g_tcpip_wait_event = ev;
    }
    return g_tcpip_wait_event;
}

int silt_tcpip_wait_state(uint32_t ep, int sock_id, uint32_t want_mask,
                          uint64_t deadline_ns, uint64_t epoch) {
    uint32_t ev = silt_tcpip_wait_event_cached(ep);
    if (!ev) {
        (void)sys_sleep(1);
        if (sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }
        return 0;
    }
    uint32_t mask = (uint32_t)sys_ipc_call(ep, TCPIP_POLL, (uint64_t)sock_id, 0, 0);
    if ((mask & (want_mask | TCPIP_READY_HUP | TCPIP_READY_ERR)) != 0) {
        return 0;
    }
    // Use sys_event_wait_any_epoch(&ev, 1, ...) so shared persistent TCPIP
    // events wake all waiting threads (#181).
    NevaStatus st = sys_event_wait_any_epoch(&ev, 1U, deadline_ns, epoch);
    if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
        errno = EINTR;
        return -1;
    }
    if (st == NEVA_STATUS_TIMED_OUT) {
        errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}

void silt_fill_sockaddr_in(struct sockaddr* addr, socklen_t* addrlen,
                           uint32_t host_ip, uint16_t host_port) {
    if (!addr || !addrlen) return;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(host_port);
    sin.sin_addr.s_addr = htonl(host_ip);
    socklen_t copy = *addrlen < sizeof(sin) ? *addrlen : (socklen_t)sizeof(sin);
    if (copy > 0) memcpy(addr, &sin, copy);
    *addrlen = sizeof(sin);
}

void silt_fill_sockaddr_in6(struct sockaddr* addr, socklen_t* addrlen,
                            const TcpipAddr6V1* a6) {
    if (!addr || !addrlen || !a6) return;
    struct sockaddr_in6 sin6;
    memset(&sin6, 0, sizeof(sin6));
    sin6.sin6_family = AF_INET6;
    sin6.sin6_port = htons(a6->port);
    memcpy(sin6.sin6_addr.s6_addr, a6->addr, sizeof(sin6.sin6_addr.s6_addr));
    sin6.sin6_scope_id = a6->scope_id;
    socklen_t copy = *addrlen < sizeof(sin6) ? *addrlen : (socklen_t)sizeof(sin6);
    if (copy > 0) memcpy(addr, &sin6, copy);
    *addrlen = sizeof(sin6);
}

void silt_socket_addref_id(int sock_id) {
    uint32_t ep = silt_tcpip_endpoint();
    if (ep != NEVA_INVALID_HANDLE && sock_id >= 0) {
        (void)sys_ipc_call(ep, TCPIP_ADDREF, (uint64_t)sock_id, 0, 0);
    }
}

void silt_socket_close_id(int sock_id) {
    uint32_t ep = silt_tcpip_endpoint();
    if (ep != NEVA_INVALID_HANDLE && sock_id >= 0) {
        (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)sock_id, 0, 0);
    }
}

int silt_socket_poll_ready(int sock_id, short events, short* revents_out,
                           int* waitable_out) {
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE || sock_id < 0) {
        *revents_out = 0x0008; // POLLERR
        *waitable_out = 0;
        return 0;
    }
    uint32_t mask = (uint32_t)sys_ipc_call(ep, TCPIP_POLL, (uint64_t)sock_id, 0, 0);
    short rev = 0;
    if (mask & TCPIP_READY_READ)  rev |= (short)(events & (0x0001 | 0x0040));
    if (mask & TCPIP_READY_WRITE) rev |= (short)(events & (0x0004 | 0x0100));
    if (mask & TCPIP_READY_HUP)   rev |= 0x0010;
    if (mask & TCPIP_READY_ERR)   rev |= 0x0008;
    *revents_out = rev;
    *waitable_out = (rev == 0) ? 1 : 0;
    return 0;
}

uint32_t silt_socket_dup_wait_event(void) {
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) return 0;
    uint32_t ev = 0;
    uint64_t r = sys_ipc_call_handle(ep, TCPIP_DUP_EVENT, 0, 0, 0, &ev);
    return ((int64_t)r == 0 && ev) ? ev : 0;
}

int socket(int domain, int type, int protocol) {
    if (domain == AF_UNIX || domain == AF_LOCAL) {
        if (protocol != 0) {
            errno = EPROTONOSUPPORT;
            return -1;
        }
        return silt_unix_socket(type);
    }
    if (domain != AF_INET && domain != AF_INET6) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    if (protocol != 0
        && !((base_type == SOCK_STREAM && protocol == IPPROTO_TCP)
             || (base_type == SOCK_DGRAM && protocol == IPPROTO_UDP))) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) {
        errno = EACCES;
        return -1;
    }
    int is_v6 = (domain == AF_INET6);
    int64_t sock_id = (int64_t)sys_ipc_call(
        ep, is_v6 ? TCPIP_SOCKET6 : TCPIP_SOCKET, (uint64_t)base_type, 0, 0);
    if (sock_id < 0) {
        errno = silt_tcpip_errno(sock_id);
        return -1;
    }
    int status_flags = O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    int fd = silt_descriptor_alloc_socket_ex(
        (int)sock_id, is_v6 ? SILT_SOCK_FLAG_IPV6 : 0U, status_flags, fd_flags);
    if (fd < 0) {
        (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)sock_id, 0, 0);
        return -1;
    }
    return fd;
}

int bind(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
    if (addr && addrlen >= sizeof(sa_family_t) && addr->sa_family == AF_UNIX) {
        return silt_unix_bind(sockfd, addr, addrlen);
    }
    int sock_id = -1;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(sockfd, &sock_id, NULL, &sock_flags) < 0) {
        return -1;
    }
    if (!addr) { errno = EFAULT; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc;
    if ((sock_flags & SILT_SOCK_FLAG_IPV6) != 0) {
        if (addrlen < sizeof(struct sockaddr_in6)) { errno = EINVAL; return -1; }
        const struct sockaddr_in6* sin6 = (const struct sockaddr_in6*)addr;
        if (sin6->sin6_family != AF_INET6) { errno = EAFNOSUPPORT; return -1; }
        TcpipAddr6V1 a6 = {
            .port = ntohs(sin6->sin6_port),
            .data_len = 0,
            .scope_id = sin6->sin6_scope_id,
        };
        memcpy(a6.addr, sin6->sin6_addr.s6_addr, sizeof(a6.addr));
        rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_BIND6, &a6, sizeof(a6), (uint64_t)sock_id, 0);
    } else {
        if (addrlen < sizeof(struct sockaddr_in)) { errno = EINVAL; return -1; }
        const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
        if (sin->sin_family != AF_INET) { errno = EAFNOSUPPORT; return -1; }
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        uint16_t port = ntohs(sin->sin_port);
        uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
        rc = (int64_t)sys_ipc_call(ep, TCPIP_BIND, (uint64_t)sock_id, packed, 0);
    }
    if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
    return 0;
}

int listen(int sockfd, int backlog) {
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (desc->kind == SILT_DESCRIPTION_UNIX_LISTEN
        || desc->kind == SILT_DESCRIPTION_UNIX_UNBOUND) {
        return silt_unix_listen(sockfd, backlog);
    }
    (void)backlog;
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_LISTEN, (uint64_t)sock_id, 0, 0);
    if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
    return 0;
}

int accept4(int sockfd, struct sockaddr* addr, socklen_t* addrlen, int flags) {
    SiltOpenDescription* desc = silt_fd_get(sockfd);
    if (!desc) return -1;
    if (desc->kind == SILT_DESCRIPTION_UNIX_LISTEN
        || desc->kind == SILT_DESCRIPTION_UNIX_UNBOUND) {
        return silt_unix_accept(sockfd, addr, addrlen, flags);
    }
    if ((flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != 0) {
        errno = EINVAL;
        return -1;
    }
    int sock_id = -1;
    int status_flags = 0;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(
            sockfd, &sock_id, &status_flags, &sock_flags) < 0) {
        return -1;
    }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    int is_v6 = (sock_flags & SILT_SOCK_FLAG_IPV6) != 0;
    int child_status = O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int child_fd_flags = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        TcpipAddr6V1 peer6 = { 0 };
        int64_t child_id = is_v6
            ? (int64_t)sys_ipc_call_buf(
                ep, TCPIP_ACCEPT6, &peer6, sizeof(peer6), (uint64_t)sock_id, 0)
            : (int64_t)sys_ipc_call(ep, TCPIP_ACCEPT, (uint64_t)sock_id, 0, 0);
        if (child_id >= 0) {
            int fd = silt_descriptor_alloc_socket_ex(
                (int)child_id, is_v6 ? SILT_SOCK_FLAG_IPV6 : 0U,
                child_status, child_fd_flags);
            if (fd < 0) {
                (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)child_id, 0, 0);
                return -1;
            }
            if (addr && addrlen) {
                if (is_v6) {
                    silt_fill_sockaddr_in6(addr, addrlen, &peer6);
                } else {
                    int64_t peer = (int64_t)sys_ipc_call(
                        ep, TCPIP_GETPEERNAME, (uint64_t)child_id, 0, 0);
                    if (!tcpip_packed_is_error(peer)) {
                        silt_fill_sockaddr_in(addr, addrlen,
                                              (uint32_t)((uint64_t)peer >> 32),
                                              (uint16_t)((uint64_t)peer & 0xFFFFU));
                    }
                }
            }
            return fd;
        }
        if (child_id != NEVA_STATUS_WOULD_BLOCK) {
            errno = silt_tcpip_errno(child_id);
            return -1;
        }
        if (status_flags & O_NONBLOCK) {
            errno = EAGAIN;
            return -1;
        }
        if (silt_tcpip_wait_state(
                ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) {
            return -1;
        }
    }
}

int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    return accept4(sockfd, addr, addrlen, 0);
}

int connect(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
    if (addr && addrlen >= sizeof(sa_family_t) && addr->sa_family == AF_UNIX) {
        return silt_unix_connect(sockfd, addr, addrlen);
    }
    int sock_id = -1;
    int status_flags = 0;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(
            sockfd, &sock_id, &status_flags, &sock_flags) < 0) {
        return -1;
    }
    if (!addr) { errno = EFAULT; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc;
    if ((sock_flags & SILT_SOCK_FLAG_IPV6) != 0) {
        if (addrlen < sizeof(struct sockaddr_in6)) { errno = EINVAL; return -1; }
        const struct sockaddr_in6* sin6 = (const struct sockaddr_in6*)addr;
        if (sin6->sin6_family != AF_INET6) { errno = EAFNOSUPPORT; return -1; }
        TcpipAddr6V1 a6 = {
            .port = ntohs(sin6->sin6_port),
            .data_len = 0,
            .scope_id = sin6->sin6_scope_id,
        };
        memcpy(a6.addr, sin6->sin6_addr.s6_addr, sizeof(a6.addr));
        rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_CONNECT6, &a6, sizeof(a6), (uint64_t)sock_id, 0);
    } else {
        if (addrlen < sizeof(struct sockaddr_in)) { errno = EINVAL; return -1; }
        const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
        if (sin->sin_family != AF_INET) { errno = EAFNOSUPPORT; return -1; }
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        uint16_t port = ntohs(sin->sin_port);
        uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
        rc = (int64_t)sys_ipc_call(ep, TCPIP_CONNECT, (uint64_t)sock_id, packed, 0);
    }
    if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }

    int64_t state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)sock_id, 0, 0);
    if (tcpip_packed_is_error(state)) { errno = silt_tcpip_errno(state); return -1; }
    int tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
    if (tcp_state == 0) {
        if (sys_ipc_call(ep, TCPIP_GETTYPE, (uint64_t)sock_id, 0, 0) == SOCK_DGRAM) {
            return 0;
        }
    }

    if (status_flags & O_NONBLOCK) {
        if (tcp_state == TCPIP_TCP_ESTABLISHED) return 0;
        errno = EINPROGRESS;
        return -1;
    }

    uint64_t epoch = sys_signal_epoch();
    uint64_t deadline = silt_socket_now_ns() + 10000000000ULL;
    for (;;) {
        state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)sock_id, 0, 0);
        if (tcpip_packed_is_error(state)) { errno = silt_tcpip_errno(state); return -1; }
        tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
        int32_t err = (int32_t)((uint64_t)state >> 32);
        if (tcp_state == TCPIP_TCP_ESTABLISHED || tcp_state == TCPIP_TCP_CLOSE_WAIT) return 0;
        if (tcp_state == TCPIP_TCP_CLOSED) {
            errno = err ? silt_tcpip_errno(err) : ECONNREFUSED;
            return -1;
        }
        if (silt_tcpip_wait_state(ep, sock_id, TCPIP_READY_WRITE, deadline, epoch) < 0) {
            return -1;
        }
    }
}

int shutdown(int sockfd, int how) {
    int sp = silt_descriptor_socketpair_shutdown(sockfd, how);
    if (sp <= 0) return sp;
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) {
        errno = EINVAL;
        return -1;
    }
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_SHUTDOWN, (uint64_t)sock_id, (uint64_t)how, 0);
    if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
    return 0;
}

int socketpair(int domain, int type, int protocol, int sv[2]) {
    if (domain != AF_UNIX && domain != AF_LOCAL) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if ((type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_STREAM || protocol != 0) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    return silt_descriptors_create_socketpair(type, sv);
}
