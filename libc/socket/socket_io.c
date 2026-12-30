#include "socket_internal.h"
#include "../fd/fd_internal.h"

ssize_t sendto(int sockfd, const void* buf, size_t len, int flags,
               const struct sockaddr* dest_addr, socklen_t addrlen) {
    if (!dest_addr && silt_descriptor_is_socketpair(sockfd)) {
        return write(sockfd, buf, len);
    }
    int sock_id = -1;
    int status_flags = 0;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(
            sockfd, &sock_id, &status_flags, &sock_flags) < 0) {
        return -1;
    }
    if (!buf && len > 0) { errno = EFAULT; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    if (dest_addr) {
        if ((sock_flags & SILT_SOCK_FLAG_IPV6) != 0) {
            if (addrlen < sizeof(struct sockaddr_in6)) { errno = EINVAL; return -1; }
            const struct sockaddr_in6* sin6 = (const struct sockaddr_in6*)dest_addr;
            if (sin6->sin6_family != AF_INET6) { errno = EAFNOSUPPORT; return -1; }
            if (len > TCPIP_IPC_CHUNK) { errno = EMSGSIZE; return -1; }
            _Alignas(8) uint8_t tmp[sizeof(TcpipAddr6V1) + TCPIP_IPC_CHUNK];
            TcpipAddr6V1 a6 = {
                .port = ntohs(sin6->sin6_port),
                .data_len = 0,
                .scope_id = sin6->sin6_scope_id,
            };
            memcpy(a6.addr, sin6->sin6_addr.s6_addr, sizeof(a6.addr));
            memcpy(tmp, &a6, sizeof(a6));
            if (len > 0) memcpy(tmp + sizeof(a6), buf, len);
            int64_t rc = (int64_t)sys_ipc_call_buf(
                ep, TCPIP_SENDTO6, tmp, (uint32_t)(sizeof(a6) + len),
                (uint64_t)(uint32_t)sock_id, 0);
            if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
            return (ssize_t)rc;
        }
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
        if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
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
            if (silt_tcpip_wait_state(
                    ep, sock_id, TCPIP_READY_WRITE, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                return -1;
            }
            continue;
        }
        if (sent > 0) break;
        if (rc == NEVA_STATUS_PEER_CLOSED && !(flags & MSG_NOSIGNAL)) {
            (void)raise(SIGPIPE);
            errno = EPIPE;
        } else {
            errno = silt_tcpip_errno(rc);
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
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(
            sockfd, &sock_id, &status_flags, &sock_flags) < 0) {
        return -1;
    }
    if (!buf && len > 0) { errno = EFAULT; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }

    int nonblock = (status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t epoch = sys_signal_epoch();
    uint64_t arg1 = (uint64_t)((uint32_t)sock_id & 0xFFFFU)
                  | ((flags & MSG_PEEK) ? (1ULL << 16) : 0ULL);

    if (src_addr) {
        if ((sock_flags & SILT_SOCK_FLAG_IPV6) != 0) {
            _Alignas(8) uint8_t tmp[sizeof(TcpipAddr6V1) + TCPIP_IPC_CHUNK];
            uint32_t max_pay = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
            uint32_t req_len = (uint32_t)sizeof(TcpipAddr6V1) + max_pay;
            uint64_t arg1_v6 = (uint64_t)(uint32_t)sock_id
                | ((flags & MSG_PEEK) ? (1ULL << 32) : 0ULL);
            for (;;) {
                int64_t rc = (int64_t)sys_ipc_call_buf(
                    ep, TCPIP_RECVFROM6, tmp, req_len, arg1_v6, 0);
                if (rc >= 0) {
                    TcpipAddr6V1 hdr;
                    memcpy(&hdr, tmp, sizeof(hdr));
                    uint32_t copy = (uint32_t)rc;
                    if (copy > len) copy = (uint32_t)len;
                    if (copy > 0) memcpy(buf, tmp + sizeof(hdr), copy);
                    silt_fill_sockaddr_in6(src_addr, addrlen, &hdr);
                    return (ssize_t)copy;
                }
                if (rc == NEVA_STATUS_WOULD_BLOCK) {
                    if (nonblock) { errno = EAGAIN; return -1; }
                    if (silt_tcpip_wait_state(
                            ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                        return -1;
                    }
                    continue;
                }
                errno = silt_tcpip_errno(rc);
                return -1;
            }
        }
        _Alignas(8) uint8_t tmp[sizeof(NevaTcpipUdpHeaderV1) + TCPIP_IPC_CHUNK];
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
                silt_fill_sockaddr_in(src_addr, addrlen, hdr.src_ip, hdr.src_port);
                return (ssize_t)copy;
            }
            if (rc == NEVA_STATUS_WOULD_BLOCK) {
                if (nonblock) { errno = EAGAIN; return -1; }
                if (silt_tcpip_wait_state(
                        ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                    return -1;
                }
                continue;
            }
            errno = silt_tcpip_errno(rc);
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
            if (silt_tcpip_wait_state(
                    ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                return got > 0 ? (ssize_t)got : -1;
            }
            continue;
        }
        if (got > 0) break;
        errno = silt_tcpip_errno(rc);
        return -1;
    }
    return (ssize_t)got;
}

ssize_t recv(int sockfd, void* buf, size_t len, int flags) {
    return recvfrom(sockfd, buf, len, flags, NULL, NULL);
}

ssize_t sendmsg(int sockfd, const struct msghdr* msg, int flags) {
    if (silt_descriptor_is_socketpair(sockfd)) {
        return silt_unix_sendmsg(sockfd, msg, flags);
    }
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
    if (silt_descriptor_is_socketpair(sockfd)) {
        return silt_unix_recvmsg(sockfd, msg, flags);
    }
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

ssize_t silt_socket_read_id(int sock_id, int status_flags, void* buf, size_t len) {
    uint32_t ep = silt_tcpip_endpoint();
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
            if (silt_tcpip_wait_state(
                    ep, sock_id, TCPIP_READY_READ, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                return -1;
            }
            continue;
        }
        errno = silt_tcpip_errno(rc);
        return -1;
    }
}

ssize_t silt_socket_write_id(int sock_id, int status_flags, const void* buf,
                             size_t len) {
    uint32_t ep = silt_tcpip_endpoint();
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
            if (silt_tcpip_wait_state(
                    ep, sock_id, TCPIP_READY_WRITE, NEVA_DEADLINE_INFINITE, epoch) < 0) {
                return -1;
            }
            continue;
        }
        if (rc == NEVA_STATUS_PEER_CLOSED) {
            (void)raise(SIGPIPE);
            errno = EPIPE;
        } else {
            errno = silt_tcpip_errno(rc);
        }
        return -1;
    }
}
