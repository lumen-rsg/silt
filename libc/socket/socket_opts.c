#include "socket_internal.h"
#include "../fd/fd_internal.h"

int getsockname(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    int sock_id = -1;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(sockfd, &sock_id, NULL, &sock_flags) < 0) {
        return -1;
    }
    if (!addr || !addrlen) { errno = EFAULT; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    if ((sock_flags & SILT_SOCK_FLAG_IPV6) != 0) {
        TcpipAddr6V1 a6 = { 0 };
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_GETSOCKNAME6, &a6, sizeof(a6), (uint64_t)sock_id, 0);
        if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
        silt_fill_sockaddr_in6(addr, addrlen, &a6);
        return 0;
    }
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_GETSOCKNAME, (uint64_t)sock_id, 0, 0);
    if (tcpip_packed_is_error(rc)) { errno = silt_tcpip_errno(rc); return -1; }
    silt_fill_sockaddr_in(addr, addrlen,
                          (uint32_t)((uint64_t)rc >> 32),
                          (uint16_t)((uint64_t)rc & 0xFFFFU));
    return 0;
}

int getpeername(int sockfd, struct sockaddr* addr, socklen_t* addrlen) {
    int sock_id = -1;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(sockfd, &sock_id, NULL, &sock_flags) < 0) {
        return -1;
    }
    if (!addr || !addrlen) { errno = EFAULT; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    if ((sock_flags & SILT_SOCK_FLAG_IPV6) != 0) {
        TcpipAddr6V1 a6 = { 0 };
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_GETPEERNAME6, &a6, sizeof(a6), (uint64_t)sock_id, 0);
        if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
        silt_fill_sockaddr_in6(addr, addrlen, &a6);
        return 0;
    }
    int64_t rc = (int64_t)sys_ipc_call(ep, TCPIP_GETPEERNAME, (uint64_t)sock_id, 0, 0);
    if (tcpip_packed_is_error(rc)) { errno = silt_tcpip_errno(rc); return -1; }
    silt_fill_sockaddr_in(addr, addrlen,
                          (uint32_t)((uint64_t)rc >> 32),
                          (uint16_t)((uint64_t)rc & 0xFFFFU));
    return 0;
}

int setsockopt(int sockfd, int level, int optname,
               const void* optval, socklen_t optlen) {
    if (silt_descriptor_is_socketpair(sockfd)) return 0;
    int sock_id = -1;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(sockfd, &sock_id, NULL, &sock_flags) < 0) {
        return -1;
    }
    if (!optval || optlen < sizeof(int)) { errno = EINVAL; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    int val = 0;
    memcpy(&val, optval, sizeof(val));
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if ((sock_flags & SILT_SOCK_FLAG_IPV6) == 0) {
            errno = ENOPROTOOPT;
            return -1;
        }
        uint64_t packed = ((uint64_t)TCPIP_OPT_IPV6_V6ONLY << 32)
            | (val ? 1ULL : 0ULL);
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_SETOPT, (uint64_t)sock_id, packed, 0);
        if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
        return 0;
    }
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
        if (level == SOL_SOCKET && optname == SO_PEERCRED) {
            if (!optval || !optlen || *optlen < sizeof(struct ucred)) {
                errno = EINVAL;
                return -1;
            }
            SiltOpenDescription* desc = silt_fd_get(sockfd);
            if (!desc || desc->kind != SILT_DESCRIPTION_SOCKETPAIR) {
                errno = EBADF;
                return -1;
            }
            uint32_t stream_h = desc->handle ? desc->handle : desc->aux_handle;
            if (!stream_h) {
                errno = ENOTCONN;
                return -1;
            }
            NevaByteStreamPeerCredV1 peer = { 0 };
            int64_t rc = (int64_t)sys_rpc(
                stream_h, BYTE_STREAM_RPC_PEER_CRED,
                (uint64_t)(uintptr_t)&peer, sizeof(peer));
            if (rc != NEVA_STATUS_OK
                || peer.magic != NEVA_BYTE_STREAM_PEER_CRED_MAGIC
                || peer.version != NEVA_BYTE_STREAM_PEER_CRED_VERSION
                || peer.size != sizeof(peer)
                || peer.pid == 0) {
                errno = ENOTSUP;
                return -1;
            }
            struct ucred cred = {
                .pid = (pid_t)peer.pid,
                .uid = (uid_t)peer.euid,
                .gid = (gid_t)peer.egid,
            };
            memcpy(optval, &cred, sizeof(cred));
            *optlen = sizeof(cred);
            return 0;
        }
        if (!optval || !optlen || *optlen < sizeof(int)) { errno = EINVAL; return -1; }
        *(int*)optval = (level == SOL_SOCKET && optname == SO_TYPE) ? SOCK_STREAM : 0;
        *optlen = sizeof(int);
        return 0;
    }
    int sock_id = -1;
    uint32_t sock_flags = 0;
    if (silt_descriptor_get_socket_ex(sockfd, &sock_id, NULL, &sock_flags) < 0) {
        return -1;
    }
    if (!optval || !optlen || *optlen < sizeof(int)) { errno = EINVAL; return -1; }
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) { errno = EACCES; return -1; }
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if ((sock_flags & SILT_SOCK_FLAG_IPV6) == 0) {
            errno = ENOPROTOOPT;
            return -1;
        }
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_GETOPT, (uint64_t)sock_id, TCPIP_OPT_IPV6_V6ONLY, 0);
        if (rc < 0) { errno = silt_tcpip_errno(rc); return -1; }
        int val = rc ? 1 : 0;
        memcpy(optval, &val, sizeof(val));
        *optlen = sizeof(val);
        return 0;
    }
    if (level == SOL_SOCKET && optname == SO_ERROR) {
        int64_t state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)sock_id, 0, 0);
        int32_t err = !tcpip_packed_is_error(state)
            ? (int32_t)((uint64_t)state >> 32) : 0;
        *(int*)optval = err ? silt_tcpip_errno(err) : 0;
        *optlen = sizeof(int);
        return 0;
    }
    if (level == SOL_SOCKET && optname == SO_TYPE) {
        int64_t stype = (int64_t)sys_ipc_call(
            ep, TCPIP_GETTYPE, (uint64_t)sock_id, 0, 0);
        *(int*)optval = (stype == SOCK_DGRAM) ? SOCK_DGRAM : SOCK_STREAM;
        *optlen = sizeof(int);
        return 0;
    }
#ifdef SO_DOMAIN
    if (level == SOL_SOCKET && optname == SO_DOMAIN) {
        *(int*)optval = (sock_flags & SILT_SOCK_FLAG_IPV6) ? AF_INET6 : AF_INET;
        *optlen = sizeof(int);
        return 0;
    }
#endif
    *(int*)optval = 0;
    *optlen = sizeof(int);
    return 0;
}

int inet_pton(int af, const char* src, void* dst) {
    if (af == AF_INET) {
        uint32_t host_ip = 0;
        if (!silt_parse_ipv4(src, &host_ip)) return 0;
        if (dst) {
            uint32_t net_ip = htonl(host_ip);
            memcpy(dst, &net_ip, sizeof(net_ip));
        }
        return 1;
    }
    if (af == AF_INET6) {
        uint8_t addr6[16];
        if (!silt_parse_ipv6(src, addr6)) return 0;
        if (dst) memcpy(dst, addr6, sizeof(addr6));
        return 1;
    }
    errno = EAFNOSUPPORT;
    return -1;
}

const char* inet_ntop(int af, const void* src, char* dst, socklen_t size) {
    if (!src || !dst) {
        errno = EFAULT;
        return NULL;
    }
    if (af == AF_INET) {
        uint32_t net_ip = 0;
        memcpy(&net_ip, src, sizeof(net_ip));
        const char* res = silt_format_ipv4(ntohl(net_ip), dst, size);
        if (!res) errno = ENOSPC;
        return res;
    }
    if (af == AF_INET6) {
        const char* res = silt_format_ipv6((const uint8_t*)src, dst, size);
        if (!res) errno = ENOSPC;
        return res;
    }
    errno = EAFNOSUPPORT;
    return NULL;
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
