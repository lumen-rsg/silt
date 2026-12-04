#include "libneva.h"
#include "inet-helpers.h"
#include "silt_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TCPIP_IPC_CHUNK 4000U

static uint32_t g_tcpip_ep = NEVA_INVALID_HANDLE;

static uint32_t tcpip_endpoint(void) {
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

static int tcpip_errno(int64_t status) {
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

static uint64_t socket_now_ns(void) {
    NevaStartupHandleV1 sys;
    if (neva_startup_find("system", &sys) != NEVA_STATUS_OK) return 0;
    return sys_rpc(sys.handle, SYSTEM_RPC_UPTIME, 0, 0) * 1000000ULL;
}

static int tcpip_wait_state(uint32_t ep, int sock_id, uint32_t want_mask,
                            uint64_t deadline_ns, uint64_t epoch) {
    uint32_t ev = 0;
    uint64_t r = sys_ipc_call_handle(ep, TCPIP_DUP_EVENT, 0, 0, 0, &ev);
    if ((int64_t)r < 0 || !ev) {
        (void)sys_sleep(1);
        if (sys_signal_epoch() != epoch) {
            errno = EINTR;
            return -1;
        }
        return 0;
    }
    uint32_t mask = (uint32_t)sys_ipc_call(ep, TCPIP_POLL, (uint64_t)sock_id, 0, 0);
    if ((mask & (want_mask | TCPIP_READY_HUP | TCPIP_READY_ERR)) != 0) {
        (void)sys_handle_close(ev);
        return 0;
    }
    NevaStatus st = sys_event_wait_epoch(ev, deadline_ns, epoch);
    (void)sys_handle_close(ev);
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

void silt_socket_addref_id(int sock_id) {
    uint32_t ep = tcpip_endpoint();
    if (ep != NEVA_INVALID_HANDLE && sock_id >= 0) {
        (void)sys_ipc_call(ep, TCPIP_ADDREF, (uint64_t)sock_id, 0, 0);
    }
}

void silt_socket_close_id(int sock_id) {
    uint32_t ep = tcpip_endpoint();
    if (ep != NEVA_INVALID_HANDLE && sock_id >= 0) {
        (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)sock_id, 0, 0);
    }
}

int silt_socket_poll_ready(int sock_id, short events, short* revents_out,
                           int* waitable_out) {
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE || sock_id < 0) {
        *revents_out = 0x0008; // POLLERR
        *waitable_out = 0;
        return 0;
    }
    uint32_t mask = (uint32_t)sys_ipc_call(ep, TCPIP_POLL, (uint64_t)sock_id, 0, 0);
    short rev = 0;
    if (mask & TCPIP_READY_READ)  rev |= (short)(events & (0x0001 | 0x0040)); // POLLIN | POLLRDNORM
    if (mask & TCPIP_READY_WRITE) rev |= (short)(events & (0x0004 | 0x0100)); // POLLOUT | POLLWRNORM
    if (mask & TCPIP_READY_HUP)   rev |= 0x0010; // POLLHUP
    if (mask & TCPIP_READY_ERR)   rev |= 0x0008; // POLLERR
    *revents_out = rev;
    *waitable_out = (rev == 0) ? 1 : 0;
    return 0;
}

uint32_t silt_socket_dup_wait_event(void) {
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) return 0;
    uint32_t ev = 0;
    uint64_t r = sys_ipc_call_handle(ep, TCPIP_DUP_EVENT, 0, 0, 0, &ev);
    return ((int64_t)r == 0 && ev) ? ev : 0;
}

int socket(int domain, int type, int protocol) {
    if (domain != AF_INET) {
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
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) {
        errno = EACCES;
        return -1;
    }
    int64_t sock_id = (int64_t)sys_ipc_call(ep, TCPIP_SOCKET, (uint64_t)base_type, 0, 0);
    if (sock_id < 0) {
        errno = tcpip_errno(sock_id);
        return -1;
    }
    int status_flags = O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    int fd = silt_descriptor_alloc_socket((int)sock_id, status_flags, fd_flags);
    if (fd < 0) {
        (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)sock_id, 0, 0);
        return -1;
    }
    return fd;
}

int bind(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    if (!addr) { errno = EFAULT; return -1; }
    if (addrlen < sizeof(struct sockaddr_in)) { errno = EINVAL; return -1; }
    const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
    if (sin->sin_family != AF_INET) { errno = EAFNOSUPPORT; return -1; }

    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    uint32_t ip = ntohl(sin->sin_addr.s_addr);
    uint16_t port = ntohs(sin->sin_port);
    uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_BIND, (uint64_t)sock_id, packed, 0);
    if (rc < 0) { errno = tcpip_errno(rc); return -1; }
    return 0;
}

int listen(int sockfd, int backlog) {
    (void)backlog;
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_LISTEN, (uint64_t)sock_id, 0, 0);
    if (rc < 0) { errno = tcpip_errno(rc); return -1; }
    return 0;
}

static void fill_sockaddr_in(struct sockaddr* addr, socklen_t* addrlen,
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

int accept(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    int sock_id = -1;
    int status_flags = 0;
    if (silt_descriptor_get_socket(sockfd, &sock_id, &status_flags) < 0) return -1;
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        int64_t child_id = (int64_t)sys_ipc_call(ep, TCPIP_ACCEPT, (uint64_t)sock_id, 0, 0);
        if (child_id >= 0) {
            int fd = silt_descriptor_alloc_socket((int)child_id, O_RDWR, 0);
            if (fd < 0) {
                (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)child_id, 0, 0);
                return -1;
            }
            if (addr && addrlen) {
                int64_t peer = (int64_t)sys_ipc_call(
                    ep, TCPIP_GETPEERNAME, (uint64_t)child_id, 0, 0);
                if (peer >= 0) {
                    fill_sockaddr_in(addr, addrlen,
                                     (uint32_t)((uint64_t)peer >> 32),
                                     (uint16_t)((uint64_t)peer & 0xFFFFU));
                }
            }
            return fd;
        }
        if (child_id != NEVA_STATUS_WOULD_BLOCK) {
            errno = tcpip_errno(child_id);
            return -1;
        }
        if (status_flags & O_NONBLOCK) {
            errno = EAGAIN;
            return -1;
        }
        if (tcpip_wait_state(ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) return -1;
    }
}

int connect(int sockfd, const struct sockaddr* addr, socklen_t addrlen) {
    int sock_id = -1;
    int status_flags = 0;
    if (silt_descriptor_get_socket(sockfd, &sock_id, &status_flags) < 0) return -1;
    if (!addr) { errno = EFAULT; return -1; }
    if (addrlen < sizeof(struct sockaddr_in)) { errno = EINVAL; return -1; }
    const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
    if (sin->sin_family != AF_INET) { errno = EAFNOSUPPORT; return -1; }

    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    uint32_t ip = ntohl(sin->sin_addr.s_addr);
    uint16_t port = ntohs(sin->sin_port);
    uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_CONNECT, (uint64_t)sock_id, packed, 0);
    if (rc < 0) { errno = tcpip_errno(rc); return -1; }

    int64_t state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)sock_id, 0, 0);
    if (state < 0) { errno = tcpip_errno(state); return -1; }
    int tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
    if (tcp_state == 0) return 0; // UDP

    if (status_flags & O_NONBLOCK) {
        if (tcp_state == TCPIP_TCP_ESTABLISHED) return 0;
        errno = EINPROGRESS;
        return -1;
    }

    uint64_t epoch = sys_signal_epoch();
    uint64_t deadline = socket_now_ns() + 10000000000ULL;
    for (;;) {
        state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)sock_id, 0, 0);
        if (state < 0) { errno = tcpip_errno(state); return -1; }
        tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
        int32_t err = (int32_t)((uint64_t)state >> 32);
        if (tcp_state == TCPIP_TCP_ESTABLISHED || tcp_state == TCPIP_TCP_CLOSE_WAIT) return 0;
        if (tcp_state == TCPIP_TCP_CLOSED) {
            errno = err ? tcpip_errno(err) : ECONNREFUSED;
            return -1;
        }
        if (tcpip_wait_state(ep, sock_id, TCPIP_READY_WRITE, deadline, epoch) < 0) return -1;
    }
}

ssize_t sendto(int sockfd, const void* buf, size_t len, int flags,
               const struct sockaddr* dest_addr, socklen_t addrlen) {
    if (!dest_addr && silt_descriptor_is_socketpair(sockfd)) {
        return write(sockfd, buf, len);
    }
    int sock_id = -1;
    int status_flags = 0;
    if (silt_descriptor_get_socket(sockfd, &sock_id, &status_flags) < 0) return -1;
    if (!buf && len > 0) { errno = EFAULT; return -1; }
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    if (dest_addr) {
        if (addrlen < sizeof(struct sockaddr_in)) { errno = EINVAL; return -1; }
        const struct sockaddr_in* sin = (const struct sockaddr_in*)dest_addr;
        if (sin->sin_family != AF_INET) { errno = EAFNOSUPPORT; return -1; }
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        uint16_t port = ntohs(sin->sin_port);
        uint32_t chunk = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
        uint64_t packed = ((uint64_t)ip << 32)
                        | ((uint64_t)((uint32_t)sock_id & 0xFFFFU) << 16)
                        | (uint64_t)port;
        int64_t rc = (int64_t)sys_ipc_call_buf(ep, TCPIP_SENDTO, buf, chunk, packed, 0);
        if (rc < 0) { errno = tcpip_errno(rc); return -1; }
        return (ssize_t)rc;
    }

    if (len == 0) return 0;
    int nonblock = (status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t epoch = sys_signal_epoch();
    size_t sent = 0;
    while (sent < len) {
        uint32_t chunk = (len - sent) > TCPIP_IPC_CHUNK
            ? TCPIP_IPC_CHUNK : (uint32_t)(len - sent);
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_SEND, (const uint8_t*)buf + sent, chunk, (uint64_t)sock_id, 0);
        if (rc > 0) {
            sent += (size_t)rc;
            if ((size_t)rc < chunk) break;
            continue;
        }
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (sent > 0) break;
            if (nonblock) { errno = EAGAIN; return -1; }
            if (tcpip_wait_state(ep, sock_id, TCPIP_READY_WRITE, NEVA_DEADLINE_INFINITE, epoch) < 0) return -1;
            continue;
        }
        if (sent > 0) break;
        if (rc == NEVA_STATUS_PEER_CLOSED && !(flags & MSG_NOSIGNAL)) {
            (void)raise(SIGPIPE);
            errno = EPIPE;
        } else {
            errno = tcpip_errno(rc);
        }
        return -1;
    }
    return (ssize_t)sent;
}

ssize_t send(int sockfd, const void* buf, size_t len, int flags) {
    return sendto(sockfd, buf, len, flags, NULL, 0);
}

ssize_t recvfrom(int sockfd, void* buf, size_t len, int flags,
                 struct sockaddr* src_addr, socklen_t* addrlen) {
    if (!src_addr && silt_descriptor_is_socketpair(sockfd)) {
        return read(sockfd, buf, len);
    }
    int sock_id = -1;
    int status_flags = 0;
    if (silt_descriptor_get_socket(sockfd, &sock_id, &status_flags) < 0) return -1;
    if (!buf && len > 0) { errno = EFAULT; return -1; }
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    int nonblock = (status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t epoch = sys_signal_epoch();
    uint64_t arg1 = (uint64_t)((uint32_t)sock_id & 0xFFFFU)
                  | ((flags & MSG_PEEK) ? (1ULL << 16) : 0ULL);

    if (src_addr) {
        uint8_t tmp[sizeof(NevaTcpipUdpHeaderV1) + TCPIP_IPC_CHUNK];
        uint32_t max_pay = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
        uint32_t req_len = (uint32_t)sizeof(NevaTcpipUdpHeaderV1) + max_pay;
        for (;;) {
            int64_t rc = (int64_t)sys_ipc_call_buf(
                ep, TCPIP_RECVFROM, tmp, req_len, arg1, 0);
            if (rc >= 0) {
                NevaTcpipUdpHeaderV1 hdr;
                memcpy(&hdr, tmp, sizeof(hdr));
                uint32_t copy = (uint32_t)rc;
                if (copy > len) copy = (uint32_t)len;
                if (copy > 0) memcpy(buf, tmp + sizeof(hdr), copy);
                fill_sockaddr_in(src_addr, addrlen, hdr.src_ip, hdr.src_port);
                return (ssize_t)copy;
            }
            if (rc == NEVA_STATUS_WOULD_BLOCK) {
                if (nonblock) { errno = EAGAIN; return -1; }
                if (tcpip_wait_state(ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) return -1;
                continue;
            }
            errno = tcpip_errno(rc);
            return -1;
        }
    }

    if (len == 0) return 0;
    size_t got = 0;
    int waitall = (flags & MSG_WAITALL) && !(flags & MSG_PEEK);
    while (got < len) {
        uint32_t chunk = (len - got) > TCPIP_IPC_CHUNK
            ? TCPIP_IPC_CHUNK : (uint32_t)(len - got);
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_RECV, (uint8_t*)buf + got, chunk, arg1, 0);
        if (rc > 0) {
            got += (size_t)rc;
            if (!waitall || got >= len) break;
            continue;
        }
        if (rc == 0) break;
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (got > 0 && !waitall) break;
            if (nonblock) {
                if (got > 0) break;
                errno = EAGAIN;
                return -1;
            }
            if (tcpip_wait_state(ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                return got > 0 ? (ssize_t)got : -1;
            }
            continue;
        }
        if (got > 0) break;
        errno = tcpip_errno(rc);
        return -1;
    }
    return (ssize_t)got;
}

ssize_t recv(int sockfd, void* buf, size_t len, int flags) {
    return recvfrom(sockfd, buf, len, flags, NULL, NULL);
}

ssize_t sendmsg(int sockfd, const struct msghdr* msg, int flags) {
    if (!msg) { errno = EFAULT; return -1; }
    ssize_t total = 0;
    for (int i = 0; i < msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        ssize_t n = sendto(sockfd, msg->msg_iov[i].iov_base,
                           msg->msg_iov[i].iov_len, flags,
                           (const struct sockaddr*)msg->msg_name,
                           msg->msg_namelen);
        if (n < 0) return total > 0 ? total : -1;
        total += n;
        if ((size_t)n < msg->msg_iov[i].iov_len) break;
    }
    return total;
}

ssize_t recvmsg(int sockfd, struct msghdr* msg, int flags) {
    if (!msg) { errno = EFAULT; return -1; }
    msg->msg_flags = 0;
    ssize_t total = 0;
    for (int i = 0; i < msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        ssize_t n = recvfrom(sockfd, msg->msg_iov[i].iov_base,
                             msg->msg_iov[i].iov_len, flags,
                             i == 0 ? (struct sockaddr*)msg->msg_name : NULL,
                             i == 0 ? &msg->msg_namelen : NULL);
        if (n < 0) return total > 0 ? total : -1;
        total += n;
        if (n == 0 || (size_t)n < msg->msg_iov[i].iov_len) break;
    }
    return total;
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
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_SHUTDOWN, (uint64_t)sock_id, (uint64_t)how, 0);
    if (rc < 0) { errno = tcpip_errno(rc); return -1; }
    return 0;
}

int getsockname(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    if (!addr || !addrlen) { errno = EFAULT; return -1; }
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_GETSOCKNAME, (uint64_t)sock_id, 0, 0);
    if (rc < 0) { errno = tcpip_errno(rc); return -1; }
    fill_sockaddr_in(addr, addrlen,
                     (uint32_t)((uint64_t)rc >> 32),
                     (uint16_t)((uint64_t)rc & 0xFFFFU));
    return 0;
}

int getpeername(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    if (!addr || !addrlen) { errno = EFAULT; return -1; }
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_GETPEERNAME, (uint64_t)sock_id, 0, 0);
    if (rc < 0) { errno = tcpip_errno(rc); return -1; }
    fill_sockaddr_in(addr, addrlen,
                     (uint32_t)((uint64_t)rc >> 32),
                     (uint16_t)((uint64_t)rc & 0xFFFFU));
    return 0;
}

int setsockopt(int sockfd, int level, int optname,
               const void* optval, socklen_t optlen) {
    if (silt_descriptor_is_socketpair(sockfd)) return 0;
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    if (!optval || optlen < sizeof(int)) { errno = EINVAL; return -1; }
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int val = *(const int*)optval;
    if (level == SOL_SOCKET && (optname == SO_REUSEADDR || optname == SO_REUSEPORT)) {
        uint64_t packed = ((uint64_t)TCPIP_OPT_REUSEADDR << 32) | (val ? 1ULL : 0ULL);
        (void)sys_ipc_call(ep, TCPIP_SETOPT, (uint64_t)sock_id, packed, 0);
        return 0;
    }
    if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
        uint64_t packed = ((uint64_t)TCPIP_OPT_NODELAY << 32) | (val ? 1ULL : 0ULL);
        (void)sys_ipc_call(ep, TCPIP_SETOPT, (uint64_t)sock_id, packed, 0);
        return 0;
    }
    if (level == SOL_SOCKET && (optname == SO_KEEPALIVE || optname == SO_SNDBUF
                                || optname == SO_RCVBUF || optname == SO_BROADCAST)) {
        return 0;
    }
    return 0;
}

int getsockopt(int sockfd, int level, int optname,
               void* optval, socklen_t* optlen) {
    if (silt_descriptor_is_socketpair(sockfd)) {
        if (!optval || !optlen || *optlen < sizeof(int)) { errno = EINVAL; return -1; }
        *(int*)optval = (level == SOL_SOCKET && optname == SO_TYPE) ? SOCK_STREAM : 0;
        *optlen = sizeof(int);
        return 0;
    }
    int sock_id = -1;
    if (silt_descriptor_get_socket(sockfd, &sock_id, NULL) < 0) return -1;
    if (!optval || !optlen || *optlen < sizeof(int)) { errno = EINVAL; return -1; }
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    if (level == SOL_SOCKET && optname == SO_ERROR) {
        int64_t state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)sock_id, 0, 0);
        int32_t err = state >= 0 ? (int32_t)((uint64_t)state >> 32) : 0;
        *(int*)optval = err ? tcpip_errno(err) : 0;
        *optlen = sizeof(int);
        return 0;
    }
    if (level == SOL_SOCKET && optname == SO_TYPE) {
        *(int*)optval = SOCK_STREAM;
        *optlen = sizeof(int);
        return 0;
    }
    *(int*)optval = 0;
    *optlen = sizeof(int);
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

ssize_t silt_socket_read_id(int sock_id, int status_flags, void* buf, size_t len) {
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EBADF; return -1; }
    if (len == 0) return 0;
    int nonblock = (status_flags & O_NONBLOCK) != 0;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        uint32_t chunk = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_RECV, buf, chunk, (uint64_t)(uint32_t)sock_id, 0);
        if (rc >= 0) return (ssize_t)rc;
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (nonblock) { errno = EAGAIN; return -1; }
            if (tcpip_wait_state(ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) return -1;
            continue;
        }
        errno = tcpip_errno(rc);
        return -1;
    }
}

ssize_t silt_socket_write_id(int sock_id, int status_flags, const void* buf,
                             size_t len) {
    uint32_t ep = tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EBADF; return -1; }
    if (len == 0) return 0;
    int nonblock = (status_flags & O_NONBLOCK) != 0;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        uint32_t chunk = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_SEND, buf, chunk, (uint64_t)(uint32_t)sock_id, 0);
        if (rc >= 0) return (ssize_t)rc;
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (nonblock) { errno = EAGAIN; return -1; }
            if (tcpip_wait_state(ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) return -1;
            continue;
        }
        if (rc == NEVA_STATUS_PEER_CLOSED) {
            (void)raise(SIGPIPE);
            errno = EPIPE;
        } else {
            errno = tcpip_errno(rc);
        }
        return -1;
    }
}

int inet_pton(int af, const char* src, void* dst) {
    if (af != AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    uint32_t host_ip = 0;
    if (!silt_parse_ipv4(src, &host_ip)) return 0;
    if (dst) {
        uint32_t net_ip = htonl(host_ip);
        memcpy(dst, &net_ip, sizeof(net_ip));
    }
    return 1;
}

const char* inet_ntop(int af, const void* src, char* dst, socklen_t size) {
    if (af != AF_INET) {
        errno = EAFNOSUPPORT;
        return NULL;
    }
    if (!src || !dst) {
        errno = EFAULT;
        return NULL;
    }
    uint32_t net_ip = 0;
    memcpy(&net_ip, src, sizeof(net_ip));
    const char* res = silt_format_ipv4(ntohl(net_ip), dst, size);
    if (!res) errno = ENOSPC;
    return res;
}

int inet_aton(const char* cp, struct in_addr* inp) {
    uint32_t host_ip = 0;
    if (!silt_parse_ipv4(cp, &host_ip)) return 0;
    if (inp) inp->s_addr = htonl(host_ip);
    return 1;
}

in_addr_t inet_addr(const char* cp) {
    struct in_addr addr;
    if (!inet_aton(cp, &addr)) return INADDR_NONE;
    return addr.s_addr;
}

char* inet_ntoa(struct in_addr in) {
    static char buf[INET_ADDRSTRLEN];
    (void)silt_format_ipv4(ntohl(in.s_addr), buf, sizeof(buf));
    return buf;
}

unsigned int if_nametoindex(const char* ifname) {
    (void)ifname;
    errno = ENXIO;
    return 0U;
}

int getifaddrs(struct ifaddrs** ifap) {
    if (!ifap) {
        errno = EFAULT;
        return -1;
    }
    *ifap = NULL;
    errno = ENOSYS;
    return -1;
}

void freeifaddrs(struct ifaddrs* ifa) {
    (void)ifa;
}
