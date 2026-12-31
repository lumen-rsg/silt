#include "silt_sys_internal.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/un.h>

#define TCPIP_IPC_CHUNK 4000U
#define SILT_SOCK_FLAG_IPV6    1U
#define SILT_SCM_RIGHTS_MAX    28U
#define SILT_UNIX_BIND_MAX     64U
#define SILT_SCM_TAG_TWO_ITEMS (1ULL << 63)
#define SILT_SCM_TAG_CONT_KIND 0x7FULL

#ifndef TCPIP_SOCKET6
#define TCPIP_SOCKET6       26
#define TCPIP_BIND6         27
#define TCPIP_CONNECT6      28
#define TCPIP_ACCEPT6       29
#define TCPIP_SENDTO6       30
#define TCPIP_RECVFROM6     31
#define TCPIP_GETSOCKNAME6  32
#define TCPIP_GETPEERNAME6  33
#define TCPIP_GETADDR6      34
#define TCPIP_GETOPT        35
#define TCPIP_OPT_IPV6_V6ONLY 3U
#endif

#ifndef IPV6_V6ONLY
#define IPV6_V6ONLY 26
#endif

typedef struct {
    uint8_t  addr[16];
    uint16_t port;
    uint16_t data_len;
    uint32_t scope_id;
} TcpipAddr6V1;

_Static_assert(sizeof(TcpipAddr6V1) == 24, "TcpipAddr6V1 layout");

typedef struct {
    int active;
    uint32_t owner_pid;
    uint32_t handle;
    uint64_t lo;
    uint64_t hi;
} SiltUnixBindEntry;

static SiltUnixBindEntry g_unix_binds[SILT_UNIX_BIND_MAX];
static uint32_t g_tcpip_ep;
static volatile uint32_t g_tcpip_wait_event;
static SiltSysLock g_net_bind_lock;

void silt_sys_net_after_fork_child(void) {
    silt_sys_lock_reset(&g_net_bind_lock);
    uint32_t ev = __atomic_exchange_n(
        &g_tcpip_wait_event, NEVA_INVALID_HANDLE, __ATOMIC_ACQ_REL);
    if (ev != NEVA_INVALID_HANDLE) (void)sys_handle_close(ev);
}

static uint32_t tcpip_endpoint(void) {
    if (g_tcpip_ep) return g_tcpip_ep;
    NevaStartupHandleV1 rec;
    if (neva_startup_find("tcpip", &rec) != NEVA_STATUS_OK || !rec.handle) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult resolved = sys_service_call(
        rec.handle, SERVICE_ACTIVATION_RPC_RESOLVE, 0, 0, 0, 0,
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
        case NEVA_STATUS_OK: return 0;
        case NEVA_STATUS_INVALID_ARGUMENT: return -EINVAL;
        case NEVA_STATUS_NO_MEMORY: return -ENOMEM;
        case NEVA_STATUS_BAD_HANDLE: return -EBADF;
        case NEVA_STATUS_ACCESS_DENIED: return -ECONNREFUSED;
        case NEVA_STATUS_ALREADY_EXISTS: return -EADDRINUSE;
        case NEVA_STATUS_NOT_FOUND: return -ENOTCONN;
        case NEVA_STATUS_BUSY: return -EBUSY;
        case NEVA_STATUS_WOULD_BLOCK: return -EAGAIN;
        case NEVA_STATUS_INTERRUPTED: return -EINTR;
        case NEVA_STATUS_TIMED_OUT: return -ETIMEDOUT;
        case NEVA_STATUS_NOT_SUPPORTED: return -EOPNOTSUPP;
        case NEVA_STATUS_PEER_CLOSED: return -ECONNRESET;
        case NEVA_STATUS_BAD_STATE: return -ENOTCONN;
        case NEVA_STATUS_LIMIT_REACHED: return -EMFILE;
        default: return -EIO;
    }
}

void silt_sys_socket_addref(int sock_id) {
    uint32_t ep = tcpip_endpoint();
    if (ep && sock_id >= 0) {
        (void)sys_ipc_call(ep, TCPIP_ADDREF, (uint64_t)sock_id, 0, 0);
    }
}

void silt_sys_socket_close_id(int sock_id) {
    uint32_t ep = tcpip_endpoint();
    if (ep && sock_id >= 0) {
        (void)sys_ipc_call(ep, TCPIP_CLOSE, (uint64_t)sock_id, 0, 0);
    }
}

uint32_t silt_sys_socket_dup_wait_event(void) {
    uint32_t ep = tcpip_endpoint();
    if (!ep) return NEVA_INVALID_HANDLE;
    uint32_t ev = NEVA_INVALID_HANDLE;
    int64_t rc = (int64_t)sys_ipc_call_handle(
        ep, TCPIP_DUP_EVENT, 0, 0, 0, &ev);
    return rc == NEVA_STATUS_OK ? ev : NEVA_INVALID_HANDLE;
}

uint32_t silt_sys_socket_wait_event_cached_ex(int* newly_acquired_out) {
    uint32_t ev = __atomic_load_n(&g_tcpip_wait_event, __ATOMIC_ACQUIRE);
    if (__builtin_expect(ev != NEVA_INVALID_HANDLE, 1)) return ev;
    uint32_t fresh = silt_sys_socket_dup_wait_event();
    if (!fresh) return NEVA_INVALID_HANDLE;
    if (newly_acquired_out) *newly_acquired_out = 1;
    (void)sys_handle_set_flags(fresh, HANDLE_FLAG_CLOEXEC);
    uint32_t expected = NEVA_INVALID_HANDLE;
    if (!__atomic_compare_exchange_n(&g_tcpip_wait_event, &expected, fresh, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        (void)sys_handle_close(fresh);
        return expected;
    }
    return fresh;
}

uint32_t silt_sys_socket_wait_event_cached(void) {
    return silt_sys_socket_wait_event_cached_ex(NULL);
}

int silt_sys_socket_poll_ready(int sock_id, short events, short* revents_out,
                               int* waitable_out) {
    uint32_t ep = tcpip_endpoint();
    if (!ep || sock_id < 0) return -EBADF;
    int64_t mask = (int64_t)sys_ipc_call(
        ep, TCPIP_POLL, (uint64_t)sock_id, 0, 0);
    if (mask < 0) return tcpip_errno(mask);
    short rev = 0;
    if ((events & POLLIN) && (mask & TCPIP_READY_READ)) rev |= POLLIN;
    if ((events & POLLOUT) && (mask & TCPIP_READY_WRITE)) rev |= POLLOUT;
    if (mask & TCPIP_READY_HUP) rev |= POLLHUP;
    if (mask & TCPIP_READY_ERR) rev |= POLLERR;
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = 1;
    return 0;
}

static int tcpip_wait_event(uint64_t deadline_ns, uint64_t epoch) {
    uint32_t ev = silt_sys_socket_wait_event_cached();
    if (ev) {
        NevaStatus st = sys_event_wait_any_epoch(&ev, 1U, deadline_ns, epoch);
        if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
            return -EINTR;
        }
        return 0;
    }
    sys_sleep(5);
    return (sys_signal_epoch() != epoch) ? -EINTR : 0;
}

long silt_sys_socket_read_id(int sock_id, int status_flags, void* buf, size_t len) {
    uint32_t ep = tcpip_endpoint();
    if (!ep || sock_id < 0) return -EBADF;
    if (len == 0) return 0;
    size_t got = 0;
    uint64_t epoch = sys_signal_epoch();
    while (got < len) {
        size_t chunk = len - got;
        if (chunk > TCPIP_IPC_CHUNK) chunk = TCPIP_IPC_CHUNK;
        int64_t rc = (int64_t)tcpip_recv(
            ep, sock_id, (uint8_t*)buf + got, (uint32_t)chunk);
        if (rc > 0) {
            got += (size_t)rc;
            if ((size_t)rc < chunk) break; // SILT-C14: short read completes without extra WOULD_BLOCK IPC
            continue;
        }
        if (rc == 0) break;
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (got > 0) break;
            if ((status_flags & O_NONBLOCK) != 0) return -EAGAIN;
            if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                return -EINTR;
            }
            continue;
        }
        if (got > 0) break;
        return tcpip_errno(rc);
    }
    return (long)got;
}

long silt_sys_socket_write_id(int sock_id, int status_flags, const void* buf,
                              size_t len) {
    uint32_t ep = tcpip_endpoint();
    if (!ep || sock_id < 0) return -EBADF;
    size_t sent = 0;
    uint64_t epoch = sys_signal_epoch();
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > TCPIP_IPC_CHUNK) chunk = TCPIP_IPC_CHUNK;
        int64_t rc = (int64_t)tcpip_send(
            ep, sock_id, (const uint8_t*)buf + sent, (uint32_t)chunk);
        if (rc < 0) {
            if (sent > 0) break;
            if (rc == NEVA_STATUS_WOULD_BLOCK && (status_flags & O_NONBLOCK) == 0) {
                if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                    return -EINTR;
                }
                continue;
            }
            return tcpip_errno(rc);
        }
        if (rc == 0) break;
        sent += (size_t)rc;
        if ((size_t)rc < chunk) break;
    }
    return (long)sent;
}

static void record_bind_cookie(uint32_t handle, uint64_t lo, uint64_t hi) {
    uint32_t pid = (uint32_t)sys_getpid();
    silt_sys_lock(&g_net_bind_lock);
    for (uint32_t i = 0; i < SILT_UNIX_BIND_MAX; i++) {
        if (!g_unix_binds[i].active) {
            g_unix_binds[i] = (SiltUnixBindEntry){
                .active = 1, .owner_pid = pid, .handle = handle, .lo = lo, .hi = hi,
            };
            break;
        }
    }
    silt_sys_unlock(&g_net_bind_lock);
}

void silt_sys_unix_close_listener(SiltSysDesc* d) {
    if (!d || !d->handle) return;
    uint32_t pid = (uint32_t)sys_getpid();
    uint32_t ep = tcpip_endpoint();
    uint64_t lo = 0, hi = 0;
    int unregister = 0;
    silt_sys_lock(&g_net_bind_lock);
    for (uint32_t i = 0; i < SILT_UNIX_BIND_MAX; i++) {
        if (g_unix_binds[i].active && g_unix_binds[i].handle == d->handle) {
            if (g_unix_binds[i].owner_pid == pid && ep != NEVA_INVALID_HANDLE) {
                lo = g_unix_binds[i].lo;
                hi = g_unix_binds[i].hi;
                unregister = 1;
            }
            g_unix_binds[i] = (SiltUnixBindEntry){ 0 };
            break;
        }
    }
    silt_sys_unlock(&g_net_bind_lock);
    if (unregister) {
        (void)sys_ipc_call(ep, TCPIP_RENDEZVOUS_UNREGISTER, lo, hi, 0);
    }
    (void)sys_handle_close(d->handle);
}

static int parse_unix_addr(const struct sockaddr* addr, socklen_t addrlen,
                           char norm[NEVA_FS_PATH_MAX + 1U]) {
    if (!addr) return -EFAULT;
    if (addrlen < sizeof(sa_family_t) + 1U
        || addrlen > sizeof(struct sockaddr_un)) {
        return -EINVAL;
    }
    const struct sockaddr_un* un = (const struct sockaddr_un*)addr;
    if (un->sun_family != AF_UNIX) return -EAFNOSUPPORT;
    size_t max_len = addrlen - offsetof(struct sockaddr_un, sun_path);
    size_t len = 0;
    while (len < max_len && un->sun_path[len] != '\0') len++;
    if (len == 0 || un->sun_path[0] == '\0') return -EINVAL;
    char raw[sizeof(un->sun_path) + 1U];
    memcpy(raw, un->sun_path, len);
    raw[len] = '\0';
    return silt_sys_normalize_path(raw, norm);
}

long silt_sys_socket(int domain, int type, int protocol) {
    (void)protocol;
    int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    int fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    int nonblock = (type & SOCK_NONBLOCK) ? O_NONBLOCK : 0;

    if (domain == AF_UNIX) {
        if (base != SOCK_STREAM) return -EPROTONOSUPPORT;
        if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
        int d = silt_sys_desc_alloc(
            SILT_SYS_UNIX_UNBOUND, 0, 0, O_RDWR | nonblock, NULL);
        if (d < 0) return d;
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) { silt_sys_desc_release(d); return fd; }
        return fd;
    }
    if (domain != AF_INET && domain != AF_INET6) return -EAFNOSUPPORT;
    if (base != SOCK_STREAM && base != SOCK_DGRAM) return -EPROTONOSUPPORT;
    if (protocol != 0
        && !((base == SOCK_STREAM && protocol == IPPROTO_TCP)
             || (base == SOCK_DGRAM && protocol == IPPROTO_UDP))) {
        return -EPROTONOSUPPORT;
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EAFNOSUPPORT;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;

    int is_v6 = (domain == AF_INET6);
    int64_t sid = (int64_t)sys_ipc_call(
        ep, is_v6 ? TCPIP_SOCKET6 : TCPIP_SOCKET, (uint64_t)base, 0, 0);
    if (sid < 0) return tcpip_errno(sid);
    int d = silt_sys_desc_alloc(
        SILT_SYS_SOCKET, (uint32_t)sid, is_v6 ? SILT_SOCK_FLAG_IPV6 : 0U,
        O_RDWR | nonblock, NULL);
    if (d < 0) { silt_sys_socket_close_id((int)sid); return d; }
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    return fd;
}

long silt_sys_socketpair(int domain, int type, int protocol, int sv[2]) {
    (void)protocol;
    if (!sv) return -EFAULT;
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (base != SOCK_STREAM) return -EPROTONOSUPPORT;
    if (silt_sys_fd_capacity(2) < 0) return -EMFILE;

    uint32_t a_r = 0, a_w = 0, b_r = 0, b_w = 0;
    if (sys_byte_stream_create(&a_r, &a_w) != NEVA_STATUS_OK
        || sys_byte_stream_create(&b_r, &b_w) != NEVA_STATUS_OK) {
        if (a_r) (void)sys_handle_close(a_r);
        if (a_w) (void)sys_handle_close(a_w);
        return -ENFILE;
    }
    int status_flags = O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    int da = silt_sys_desc_alloc(
        SILT_SYS_SOCKETPAIR, a_r,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        status_flags, NULL);
    if (da < 0) {
        (void)sys_handle_close(a_r); (void)sys_handle_close(a_w);
        (void)sys_handle_close(b_r); (void)sys_handle_close(b_w);
        return da;
    }
    g_silt_sys_descs[da].aux_handle = b_w;

    int db = silt_sys_desc_alloc(
        SILT_SYS_SOCKETPAIR, b_r,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        status_flags, NULL);
    if (db < 0) {
        silt_sys_desc_release(da);
        (void)sys_handle_close(b_r); (void)sys_handle_close(a_w);
        return db;
    }
    g_silt_sys_descs[db].aux_handle = a_w;

    int fda = silt_sys_fd_alloc_from(da, 0, fd_flags);
    int fdb = silt_sys_fd_alloc_from(db, 0, fd_flags);
    if (fda < 0 || fdb < 0) {
        if (fda >= 0) (void)silt_sys_close(fda); else silt_sys_desc_release(da);
        if (fdb >= 0) (void)silt_sys_close(fdb); else silt_sys_desc_release(db);
        return -EMFILE;
    }
    silt_sys_fd_sync_cloexec(da);
    silt_sys_fd_sync_cloexec(db);
    sv[0] = fda;
    sv[1] = fdb;
    return 0;
}

long silt_sys_bind(int fd, const struct sockaddr* addr, socklen_t addrlen) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_UNIX_UNBOUND) {
        char norm[NEVA_FS_PATH_MAX + 1U];
        int rc = parse_unix_addr(addr, addrlen, norm);
        if (rc < 0) return rc;
        uint32_t ep = tcpip_endpoint();
        if (!ep) return -EACCES;

        uint64_t cookie[2] = { 0, 0 };
        if (silt_sys_getrandom(cookie, sizeof(cookie), 0) != (long)sizeof(cookie)
            || (cookie[0] == 0 && cookie[1] == 0)) {
            return -EIO;
        }

        int mfd = (int)silt_sys_openat(AT_FDCWD, norm, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (mfd < 0) return mfd == -EEXIST ? -EADDRINUSE : mfd;
        uint32_t listen_r = 0, listen_w = 0;
        if (sys_byte_stream_create(&listen_r, &listen_w) != NEVA_STATUS_OK) {
            (void)silt_sys_close(mfd);
            (void)silt_sys_unlinkat(AT_FDCWD, norm, 0);
            return -ENOMEM;
        }
        int64_t reg = (int64_t)sys_ipc_call(
            ep, TCPIP_RENDEZVOUS_REGISTER, cookie[0], cookie[1], listen_w);
        (void)sys_handle_close(listen_w);
        long wrc = (reg == NEVA_STATUS_OK)
            ? silt_sys_write(mfd, cookie, sizeof(cookie)) : -1;
        if (reg != NEVA_STATUS_OK || wrc != (long)sizeof(cookie)) {
            if (reg == NEVA_STATUS_OK) {
                (void)sys_ipc_call(ep, TCPIP_RENDEZVOUS_UNREGISTER, cookie[0], cookie[1], 0);
            }
            (void)sys_handle_close(listen_r);
            (void)silt_sys_close(mfd);
            (void)silt_sys_unlinkat(AT_FDCWD, norm, 0);
            return -EIO;
        }
        (void)silt_sys_close(mfd);

        d->kind = SILT_SYS_UNIX_LISTEN;
        d->handle = listen_r;
        d->rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
        strcpy(d->path, norm);
        record_bind_cookie(listen_r, cookie[0], cookie[1]);
        silt_sys_fd_sync_cloexec((int)g_silt_sys_fds[fd].desc_idx - 1);
        return 0;
    }
    if (d->kind != SILT_SYS_SOCKET) return -ENOTSOCK;
    if (!addr) return -EFAULT;
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    if ((d->rights & SILT_SOCK_FLAG_IPV6) != 0) {
        if (addrlen < sizeof(struct sockaddr_in6)) return -EINVAL;
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
        if (in6->sin6_family != AF_INET6) return -EAFNOSUPPORT;
        TcpipAddr6V1 a6 = {
            .port = ntohs(in6->sin6_port),
            .data_len = 0,
            .scope_id = in6->sin6_scope_id,
        };
        memcpy(a6.addr, in6->sin6_addr.s6_addr, sizeof(a6.addr));
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_BIND6, &a6, sizeof(a6), (uint64_t)d->handle, 0);
        return tcpip_errno(rc);
    }
    if (addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
    const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
    if (in->sin_family != AF_INET) return -EAFNOSUPPORT;
    uint64_t packed = ((uint64_t)ntohl(in->sin_addr.s_addr) << 32)
        | (uint64_t)ntohs(in->sin_port);
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_BIND, (uint64_t)d->handle, packed, 0);
    return tcpip_errno(rc);
}

long silt_sys_listen(int fd, int backlog) {
    (void)backlog;
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_UNIX_LISTEN) return 0;
    if (d->kind != SILT_SYS_SOCKET) return -ENOTSOCK;
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_LISTEN, (uint64_t)d->handle, 0, 0);
    return tcpip_errno(rc);
}

int silt_sys_unix_listen_poll_ready(SiltSysDesc* d, short events,
                                    short* revents_out, int* waitable_out) {
    if (!d || d->kind != SILT_SYS_UNIX_LISTEN) return -EBADF;
    int64_t q = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    short rev = 0;
    if (q < 0) rev |= POLLERR;
    else {
        if ((events & POLLIN) && (q & NEVA_BYTE_STREAM_READABLE)) rev |= POLLIN;
        if (q & NEVA_BYTE_STREAM_PEER_CLOSED) rev |= POLLHUP;
    }
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = (rev == 0) ? 1 : 0;
    return 0;
}

static void fill_sockaddr_in(struct sockaddr* addr, socklen_t* addrlen,
                             uint32_t host_ip, uint16_t host_port) {
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_port = htons(host_port);
    in.sin_addr.s_addr = htonl(host_ip);
    socklen_t copy = *addrlen < sizeof(in) ? *addrlen : (socklen_t)sizeof(in);
    if (copy > 0) memcpy(addr, &in, copy);
    *addrlen = sizeof(in);
}

static void fill_sockaddr_in6(struct sockaddr* addr, socklen_t* addrlen,
                              const TcpipAddr6V1* a6) {
    struct sockaddr_in6 in6;
    memset(&in6, 0, sizeof(in6));
    in6.sin6_family = AF_INET6;
    in6.sin6_port = htons(a6->port);
    memcpy(in6.sin6_addr.s6_addr, a6->addr, sizeof(in6.sin6_addr.s6_addr));
    in6.sin6_scope_id = a6->scope_id;
    socklen_t copy = *addrlen < sizeof(in6) ? *addrlen : (socklen_t)sizeof(in6);
    if (copy > 0) memcpy(addr, &in6, copy);
    *addrlen = sizeof(in6);
}

long silt_sys_accept4(int fd, struct sockaddr* addr, socklen_t* addrlen, int flags) {
    if ((flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != 0) return -EINVAL;
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;

    if (d->kind == SILT_SYS_UNIX_LISTEN) {
        uint64_t epoch = sys_signal_epoch();
        for (;;) {
            uint8_t marker = 0;
            int64_t got = (int64_t)sys_rpc(
                d->handle, BYTE_STREAM_RPC_READ,
                (uint64_t)(uintptr_t)&marker, 1);
            if (got == NEVA_STATUS_WOULD_BLOCK) {
                if (d->status_flags & O_NONBLOCK) return -EAGAIN;
                int64_t ev = (int64_t)sys_rpc(
                    d->handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
                if (ev <= 0 || ev > UINT32_MAX) { sys_sleep(1); continue; }
                // Re-check after arming the one-shot change event to avoid lost wakeups.
                got = (int64_t)sys_rpc(
                    d->handle, BYTE_STREAM_RPC_READ,
                    (uint64_t)(uintptr_t)&marker, 1);
                if (got == NEVA_STATUS_WOULD_BLOCK) {
                    NevaStatus st = sys_event_wait_epoch(
                        (uint32_t)ev, NEVA_DEADLINE_INFINITE, epoch);
                    (void)sys_handle_close((uint32_t)ev);
                    if (st == NEVA_STATUS_INTERRUPTED) return -EINTR;
                    continue;
                }
                (void)sys_handle_close((uint32_t)ev);
            }
            if (got == 1) {
                int64_t c2s_r = (int64_t)sys_rpc(
                    d->handle, BYTE_STREAM_RPC_RECV_HANDLE, 0, 0);
                int64_t s2c_w = c2s_r > 0 ? (int64_t)sys_rpc(
                    d->handle, BYTE_STREAM_RPC_RECV_HANDLE, 0, 0) : -1;
                if (c2s_r <= 0 || s2c_w <= 0) {
                    if (c2s_r > 0) (void)sys_handle_close((uint32_t)c2s_r);
                    if (s2c_w > 0) (void)sys_handle_close((uint32_t)s2c_w);
                    return -ECONNABORTED;
                }
                int nd = silt_sys_desc_alloc(
                    SILT_SYS_SOCKETPAIR, (uint32_t)c2s_r,
                    HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
                    O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), NULL);
                if (nd < 0) {
                    (void)sys_handle_close((uint32_t)c2s_r);
                    (void)sys_handle_close((uint32_t)s2c_w);
                    return nd;
                }
                g_silt_sys_descs[nd].aux_handle = (uint32_t)s2c_w;
                int nfd = silt_sys_fd_alloc_from(
                    nd, 0, (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
                if (nfd < 0) { silt_sys_desc_release(nd); return nfd; }
                silt_sys_fd_sync_cloexec(nd);
                if (addr && addrlen) {
                    struct sockaddr_un un = { .sun_family = AF_UNIX };
                    socklen_t copy = *addrlen < sizeof(sa_family_t)
                        ? *addrlen : (socklen_t)sizeof(sa_family_t);
                    if (copy > 0) memcpy(addr, &un, copy);
                    *addrlen = sizeof(sa_family_t);
                }
                return nfd;
            }
            return -ECONNABORTED;
        }
    }

    if (d->kind != SILT_SYS_SOCKET) return -ENOTSOCK;
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    int is_v6 = (d->rights & SILT_SOCK_FLAG_IPV6) != 0;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        TcpipAddr6V1 peer6 = { 0 };
        int64_t rc = is_v6
            ? (int64_t)sys_ipc_call_buf(
                ep, TCPIP_ACCEPT6, &peer6, sizeof(peer6), (uint64_t)d->handle, 0)
            : (int64_t)sys_ipc_call(
                ep, TCPIP_ACCEPT, (uint64_t)d->handle, 0, 0);
        if (rc >= 0) {
            int nd = silt_sys_desc_alloc(
                SILT_SYS_SOCKET, (uint32_t)rc,
                is_v6 ? SILT_SOCK_FLAG_IPV6 : 0U,
                O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), NULL);
            if (nd < 0) { silt_sys_socket_close_id((int)rc); return nd; }
            int nfd = silt_sys_fd_alloc_from(nd, 0, (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
            if (nfd < 0) { silt_sys_desc_release(nd); return nfd; }
            if (addr && addrlen) {
                if (is_v6) {
                    fill_sockaddr_in6(addr, addrlen, &peer6);
                } else {
                    int64_t peer = (int64_t)sys_ipc_call(
                        ep, TCPIP_GETPEERNAME, (uint64_t)rc, 0, 0);
                    if (!tcpip_packed_is_error(peer)) {
                        fill_sockaddr_in(addr, addrlen,
                                         (uint32_t)((uint64_t)peer >> 32),
                                         (uint16_t)((uint64_t)peer & 0xFFFFU));
                    }
                }
            }
            return nfd;
        }
        if (rc == NEVA_STATUS_WOULD_BLOCK && (d->status_flags & O_NONBLOCK) == 0) {
            if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                return -EINTR;
            }
            continue;
        }
        return tcpip_errno(rc);
    }
}

long silt_sys_connect(int fd, const struct sockaddr* addr, socklen_t addrlen) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_UNIX_UNBOUND) {
        char norm[NEVA_FS_PATH_MAX + 1U];
        int rc = parse_unix_addr(addr, addrlen, norm);
        if (rc < 0) return rc;
        uint32_t ep = tcpip_endpoint();
        if (!ep) return -EACCES;

        int mfd = (int)silt_sys_openat(AT_FDCWD, norm, O_RDONLY, 0);
        if (mfd < 0) return mfd;
        uint64_t cookie[2] = { 0, 0 };
        long rlen = silt_sys_read(mfd, cookie, sizeof(cookie));
        (void)silt_sys_close(mfd);
        if (rlen != (long)sizeof(cookie)) return -ECONNREFUSED;

        uint32_t listen_w = NEVA_INVALID_HANDLE;
        int64_t look = (int64_t)sys_ipc_call_handle(
            ep, TCPIP_RENDEZVOUS_LOOKUP, cookie[0], cookie[1], 0, &listen_w);
        if (look != NEVA_STATUS_OK || !listen_w) return -ECONNREFUSED;

        uint32_t c2s_r = 0, c2s_w = 0, s2c_r = 0, s2c_w = 0;
        if (sys_byte_stream_create(&c2s_r, &c2s_w) != NEVA_STATUS_OK
            || sys_byte_stream_create(&s2c_r, &s2c_w) != NEVA_STATUS_OK) {
            if (c2s_r) (void)sys_handle_close(c2s_r);
            if (c2s_w) (void)sys_handle_close(c2s_w);
            (void)sys_handle_close(listen_w);
            return -ENOMEM;
        }
        uint8_t marker = 1U;
        int64_t h1 = (int64_t)sys_rpc(listen_w, BYTE_STREAM_RPC_SEND_HANDLE, c2s_r, 0);
        int64_t h2 = h1 == NEVA_STATUS_OK
            ? (int64_t)sys_rpc(listen_w, BYTE_STREAM_RPC_SEND_HANDLE, s2c_w, 0) : -1;
        int64_t b1 = h2 == NEVA_STATUS_OK
            ? (int64_t)sys_rpc(listen_w, BYTE_STREAM_RPC_WRITE,
                               (uint64_t)(uintptr_t)&marker, 1) : -1;
        (void)sys_handle_close(c2s_r);
        (void)sys_handle_close(s2c_w);
        (void)sys_handle_close(listen_w);
        if (b1 != 1) {
            (void)sys_handle_close(s2c_r);
            (void)sys_handle_close(c2s_w);
            return -ECONNREFUSED;
        }
        d->kind = SILT_SYS_SOCKETPAIR;
        d->handle = s2c_r;
        d->aux_handle = c2s_w;
        d->rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
        strcpy(d->path, norm);
        silt_sys_fd_sync_cloexec((int)g_silt_sys_fds[fd].desc_idx - 1);
        return 0;
    }
    if (d->kind != SILT_SYS_SOCKET) return -ENOTSOCK;
    if (!addr) return -EFAULT;
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    int64_t rc;
    if ((d->rights & SILT_SOCK_FLAG_IPV6) != 0) {
        if (addrlen < sizeof(struct sockaddr_in6)) return -EINVAL;
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
        if (in6->sin6_family != AF_INET6) return -EAFNOSUPPORT;
        TcpipAddr6V1 a6 = {
            .port = ntohs(in6->sin6_port),
            .data_len = 0,
            .scope_id = in6->sin6_scope_id,
        };
        memcpy(a6.addr, in6->sin6_addr.s6_addr, sizeof(a6.addr));
        rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_CONNECT6, &a6, sizeof(a6), (uint64_t)d->handle, 0);
    } else {
        if (addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
        const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
        if (in->sin_family != AF_INET) return -EAFNOSUPPORT;
        uint64_t packed = ((uint64_t)ntohl(in->sin_addr.s_addr) << 32)
            | (uint64_t)ntohs(in->sin_port);
        rc = (int64_t)sys_ipc_call(
            ep, TCPIP_CONNECT, (uint64_t)d->handle, packed, 0);
    }
    if (rc < 0) return tcpip_errno(rc);

    int64_t state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)d->handle, 0, 0);
    if (tcpip_packed_is_error(state)) return tcpip_errno(state);
    int tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
    if (tcp_state == 0) {
        int64_t stype = (int64_t)sys_ipc_call(
            ep, TCPIP_GETTYPE, (uint64_t)d->handle, 0, 0);
        if (stype == SOCK_DGRAM) return 0;
    }

    if (d->status_flags & O_NONBLOCK) {
        return tcp_state == TCPIP_TCP_ESTABLISHED ? 0 : -EINPROGRESS;
    }

    uint64_t deadline = silt_sys_now_ns() + 10000000000ULL;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)d->handle, 0, 0);
        if (tcpip_packed_is_error(state)) {
            return tcpip_errno(state);
        }
        tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
        int32_t err = (int32_t)((uint64_t)state >> 32);
        if (tcp_state == TCPIP_TCP_ESTABLISHED || tcp_state == TCPIP_TCP_CLOSE_WAIT) {
            return 0;
        }
        if (tcp_state == TCPIP_TCP_CLOSED) {
            return err ? tcpip_errno(err) : -ECONNREFUSED;
        }
        uint64_t now = silt_sys_now_ns();
        if (now >= deadline) {
            return -ETIMEDOUT;
        }
        uint64_t step = now + 50000000ULL;
        if (step > deadline) step = deadline;
        if (tcpip_wait_event(step, epoch) < 0) {
            return -EINTR;
        }
    }
}

static long sock_name_query(int fd, struct sockaddr* addr, socklen_t* addrlen,
                            uint32_t method) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (!addr || !addrlen) return -EFAULT;
    if (d->kind == SILT_SYS_UNIX_UNBOUND || d->kind == SILT_SYS_UNIX_LISTEN
        || d->kind == SILT_SYS_SOCKETPAIR) {
        struct sockaddr_un un = { .sun_family = AF_UNIX };
        socklen_t copy = *addrlen < sizeof(un) ? *addrlen : sizeof(un);
        memcpy(addr, &un, copy);
        *addrlen = sizeof(sa_family_t);
        return 0;
    }
    if (d->kind != SILT_SYS_SOCKET) return -ENOTSOCK;
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    if ((d->rights & SILT_SOCK_FLAG_IPV6) != 0) {
        uint32_t method6 = (method == TCPIP_GETPEERNAME)
            ? TCPIP_GETPEERNAME6 : TCPIP_GETSOCKNAME6;
        TcpipAddr6V1 a6 = { 0 };
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, method6, &a6, sizeof(a6), (uint64_t)d->handle, 0);
        if (rc < 0) return tcpip_errno(rc);
        fill_sockaddr_in6(addr, addrlen, &a6);
        return 0;
    }
    int64_t rc = (int64_t)sys_ipc_call(ep, method, (uint64_t)d->handle, 0, 0);
    if (tcpip_packed_is_error(rc)) return tcpip_errno(rc);
    fill_sockaddr_in(addr, addrlen,
                     (uint32_t)((uint64_t)rc >> 32),
                     (uint16_t)((uint64_t)rc & 0xFFFFU));
    return 0;
}

long silt_sys_getsockname(int fd, struct sockaddr* addr, socklen_t* addrlen) {
    return sock_name_query(fd, addr, addrlen, TCPIP_GETSOCKNAME);
}

long silt_sys_getpeername(int fd, struct sockaddr* addr, socklen_t* addrlen) {
    return sock_name_query(fd, addr, addrlen, TCPIP_GETPEERNAME);
}

long silt_sys_setsockopt(int fd, int level, int optname, const void* optval,
                         socklen_t optlen) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_SOCKET && d->kind != SILT_SYS_SOCKETPAIR
        && d->kind != SILT_SYS_UNIX_UNBOUND && d->kind != SILT_SYS_UNIX_LISTEN) {
        return -ENOTSOCK;
    }
    if (level == IPPROTO_TCP
        && (optname == TCP_FASTOPEN || optname == TCP_FASTOPEN_CONNECT)) {
        return -ENOPROTOOPT;
    }
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if (d->kind != SILT_SYS_SOCKET
            || (d->rights & SILT_SOCK_FLAG_IPV6) == 0) {
            return -ENOPROTOOPT;
        }
        if (!optval || optlen < sizeof(int)) return -EINVAL;
        uint32_t ep = tcpip_endpoint();
        if (!ep) return -EACCES;
        int val = 0;
        memcpy(&val, optval, sizeof(val));
        uint64_t packed = ((uint64_t)TCPIP_OPT_IPV6_V6ONLY << 32)
            | (val ? 1ULL : 0ULL);
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_SETOPT, (uint64_t)d->handle, packed, 0);
        return tcpip_errno(rc);
    }
    if (d->kind == SILT_SYS_SOCKET && optval && optlen >= sizeof(int)) {
        uint32_t ep = tcpip_endpoint();
        int val = 0;
        memcpy(&val, optval, sizeof(val));
        if (ep && level == SOL_SOCKET
            && (optname == SO_REUSEADDR || optname == SO_REUSEPORT)) {
            uint64_t packed = ((uint64_t)TCPIP_OPT_REUSEADDR << 32)
                | (val ? 1ULL : 0ULL);
            (void)sys_ipc_call(ep, TCPIP_SETOPT, d->handle, packed, 0);
        } else if (ep && level == IPPROTO_TCP && optname == TCP_NODELAY) {
            uint64_t packed = ((uint64_t)TCPIP_OPT_NODELAY << 32)
                | (val ? 1ULL : 0ULL);
            (void)sys_ipc_call(ep, TCPIP_SETOPT, d->handle, packed, 0);
        }
    }
    return 0;
}

long silt_sys_getsockopt(int fd, int level, int optname, void* optval,
                         socklen_t* optlen) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (level == SOL_SOCKET && optname == SO_PEERCRED) {
        if (d->kind != SILT_SYS_SOCKET && d->kind != SILT_SYS_SOCKETPAIR
            && d->kind != SILT_SYS_UNIX_UNBOUND && d->kind != SILT_SYS_UNIX_LISTEN) {
            return -ENOTSOCK;
        }
        if (d->kind != SILT_SYS_SOCKETPAIR) return -ENOTSUP;
        if (!optval || !optlen || *optlen < sizeof(struct ucred)) return -EINVAL;
        uint32_t stream_h = d->handle ? d->handle : d->aux_handle;
        if (!stream_h) return -ENOTCONN;
        NevaByteStreamPeerCredV1 peer = { 0 };
        int64_t rc = (int64_t)sys_rpc(
            stream_h, BYTE_STREAM_RPC_PEER_CRED,
            (uint64_t)(uintptr_t)&peer, sizeof(peer));
        if (rc != NEVA_STATUS_OK
            || peer.magic != NEVA_BYTE_STREAM_PEER_CRED_MAGIC
            || peer.version != NEVA_BYTE_STREAM_PEER_CRED_VERSION
            || peer.size != sizeof(peer)
            || peer.pid == 0) {
            return -ENOTSUP;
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
    if (level == SOL_SOCKET && optname == SO_ERROR && d->kind == SILT_SYS_SOCKET) {
        if (!optval || !optlen || *optlen < sizeof(int)) return -EINVAL;
        int err_val = 0;
        uint32_t ep = tcpip_endpoint();
        if (ep) {
            int64_t st = (int64_t)sys_ipc_call(
                ep, TCPIP_GETSTATE, (uint64_t)d->handle, 0, 0);
            if (tcpip_packed_is_error(st)) {
                err_val = -tcpip_errno(st);
            } else {
                int32_t raw_err = (int32_t)((uint64_t)st >> 32);
                if (raw_err < 0) err_val = -tcpip_errno(raw_err);
            }
        }
        memcpy(optval, &err_val, sizeof(err_val));
        *optlen = sizeof(err_val);
        return 0;
    }
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if (d->kind != SILT_SYS_SOCKET
            || (d->rights & SILT_SOCK_FLAG_IPV6) == 0) {
            return -ENOPROTOOPT;
        }
        if (!optval || !optlen || *optlen < sizeof(int)) return -EINVAL;
        uint32_t ep = tcpip_endpoint();
        if (!ep) return -EACCES;
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_GETOPT, (uint64_t)d->handle, TCPIP_OPT_IPV6_V6ONLY, 0);
        if (rc < 0) return tcpip_errno(rc);
        int val = rc ? 1 : 0;
        memcpy(optval, &val, sizeof(val));
        *optlen = sizeof(val);
        return 0;
    }
    if (level == IPPROTO_IP && optname == IP_OPTIONS) {
        if (!optlen) return -EFAULT;
        *optlen = 0;
        return 0;
    }
    if (level == SOL_SOCKET || level == IPPROTO_TCP) {
        if (optval && optlen && *optlen >= sizeof(int)) {
            int val = 0;
            if (level == SOL_SOCKET) {
                if (d->kind == SILT_SYS_SOCKET && optname == SO_TYPE) {
                    uint32_t ep = tcpip_endpoint();
                    int64_t stype = ep ? (int64_t)sys_ipc_call(
                        ep, TCPIP_GETTYPE, (uint64_t)d->handle, 0, 0) : -1;
                    val = (stype == SOCK_DGRAM) ? SOCK_DGRAM : SOCK_STREAM;
                } else if (d->kind == SILT_SYS_SOCKET && optname == SO_ACCEPTCONN) {
                    uint32_t ep = tcpip_endpoint();
                    int64_t st = ep ? (int64_t)sys_ipc_call(
                        ep, TCPIP_GETSTATE, (uint64_t)d->handle, 0, 0) : -1;
                    val = (!tcpip_packed_is_error(st)
                           && ((uint64_t)st & 0xFFFFFFFFU) == TCPIP_TCP_LISTEN)
                        ? 1 : 0;
                } else if (optname == SO_TYPE) {
                    val = SOCK_STREAM;
                } else if (optname == SO_SNDBUF || optname == SO_RCVBUF) {
                    val = (int)NEVA_BYTE_STREAM_CAPACITY;
                } else if (optname == SO_DOMAIN) {
                    if (d->kind == SILT_SYS_SOCKET) {
                        val = (d->rights & SILT_SOCK_FLAG_IPV6)
                            ? AF_INET6 : AF_INET;
                    } else {
                        val = AF_UNIX;
                    }
                } else if (optname == SO_ACCEPTCONN) {
                    val = (d->kind == SILT_SYS_UNIX_LISTEN) ? 1 : 0;
                }
            }
            memcpy(optval, &val, sizeof(int));
            *optlen = sizeof(int);
        }
        return 0;
    }
    return -ENOPROTOOPT;
}

long silt_sys_sendto(int fd, const void* buf, size_t len, int flags,
                     const struct sockaddr* addr, socklen_t addrlen) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (!buf && len > 0) return -EFAULT;
    if (!addr) {
        if (d->kind != SILT_SYS_SOCKET) return silt_sys_write(fd, buf, len);
    }
    if (d->kind != SILT_SYS_SOCKET) {
        return addr ? -EISCONN : silt_sys_write(fd, buf, len);
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    int sock_id = (int)d->handle;

    if (addr) {
        if ((d->rights & SILT_SOCK_FLAG_IPV6) != 0) {
            if (addrlen < sizeof(struct sockaddr_in6)) return -EINVAL;
            const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
            if (in6->sin6_family != AF_INET6) return -EAFNOSUPPORT;
            if (len > TCPIP_IPC_CHUNK) return -EMSGSIZE;
            uint8_t tmp[sizeof(TcpipAddr6V1) + TCPIP_IPC_CHUNK];
            TcpipAddr6V1 a6 = {
                .port = ntohs(in6->sin6_port),
                .data_len = 0,
                .scope_id = in6->sin6_scope_id,
            };
            memcpy(a6.addr, in6->sin6_addr.s6_addr, sizeof(a6.addr));
            memcpy(tmp, &a6, sizeof(a6));
            if (len > 0) memcpy(tmp + sizeof(a6), buf, len);
            int64_t rc = (int64_t)sys_ipc_call_buf(
                ep, TCPIP_SENDTO6, tmp, (uint32_t)(sizeof(a6) + len),
                (uint64_t)(uint32_t)sock_id, 0);
            if (rc < 0) return tcpip_errno(rc);
            return (long)rc;
        }
        if (addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
        const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
        if (sin->sin_family != AF_INET) return -EAFNOSUPPORT;
        if (len > TCPIP_IPC_CHUNK) return -EMSGSIZE;
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        uint16_t port = ntohs(sin->sin_port);
        uint64_t packed = ((uint64_t)ip << 32)
                        | ((uint64_t)((uint32_t)sock_id & 0xFFFFU) << 16)
                        | (uint64_t)port;
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_SENDTO, len > 0 ? buf : "", (uint32_t)len, packed, 0);
        if (rc < 0) return tcpip_errno(rc);
        return (long)rc;
    }

    int nonblock = (d->status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    size_t sent = 0;
    uint64_t epoch = sys_signal_epoch();
    while (sent < len) {
        uint32_t chunk = (len - sent) > TCPIP_IPC_CHUNK
            ? TCPIP_IPC_CHUNK : (uint32_t)(len - sent);
        int64_t rc = (int64_t)tcpip_send(
            ep, sock_id, (const uint8_t*)buf + sent, chunk);
        if (rc > 0) {
            sent += (size_t)rc;
            if ((size_t)rc < chunk) break;
            continue;
        }
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (sent > 0) break;
            if (nonblock) return -EAGAIN;
            if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                return -EINTR;
            }
            continue;
        }
        if (sent > 0) break;
        if (rc == NEVA_STATUS_PEER_CLOSED && !(flags & MSG_NOSIGNAL)) {
            (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
            return -EPIPE;
        }
        return tcpip_errno(rc);
    }
    return (long)sent;
}

long silt_sys_recvfrom(int fd, void* buf, size_t len, int flags,
                       struct sockaddr* addr, socklen_t* addrlen) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (!buf && len > 0) return -EFAULT;
    if (d->kind != SILT_SYS_SOCKET) {
        if (addr && addrlen) *addrlen = 0;
        return silt_sys_read(fd, buf, len);
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    int sock_id = (int)d->handle;
    int nonblock = (d->status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t arg1 = (uint64_t)((uint32_t)sock_id & 0xFFFFU)
                  | ((flags & MSG_PEEK) ? (1ULL << 16) : 0ULL);

    if (addr) {
        if ((d->rights & SILT_SOCK_FLAG_IPV6) != 0) {
            uint8_t tmp[sizeof(TcpipAddr6V1) + TCPIP_IPC_CHUNK];
            uint32_t max_pay = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
            uint32_t req_len = (uint32_t)sizeof(TcpipAddr6V1) + max_pay;
            uint64_t arg1_v6 = (uint64_t)(uint32_t)sock_id
                | ((flags & MSG_PEEK) ? (1ULL << 32) : 0ULL);
            uint64_t epoch = sys_signal_epoch();
            for (;;) {
                int64_t rc = (int64_t)sys_ipc_call_buf(
                    ep, TCPIP_RECVFROM6, tmp, req_len, arg1_v6, 0);
                if (rc >= 0) {
                    TcpipAddr6V1 hdr;
                    memcpy(&hdr, tmp, sizeof(hdr));
                    uint32_t copy = (uint32_t)rc;
                    if (copy > len) copy = (uint32_t)len;
                    if (copy > 0) memcpy(buf, tmp + sizeof(hdr), copy);
                    if (addrlen) fill_sockaddr_in6(addr, addrlen, &hdr);
                    return (long)copy;
                }
                if (rc == NEVA_STATUS_WOULD_BLOCK && !nonblock) {
                    if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                        return -EINTR;
                    }
                    continue;
                }
                return tcpip_errno(rc);
            }
        }
        uint8_t tmp[sizeof(NevaTcpipUdpHeaderV1) + TCPIP_IPC_CHUNK];
        uint32_t max_pay = len > TCPIP_IPC_CHUNK ? TCPIP_IPC_CHUNK : (uint32_t)len;
        uint32_t req_len = (uint32_t)sizeof(NevaTcpipUdpHeaderV1) + max_pay;
        uint64_t epoch = sys_signal_epoch();
        for (;;) {
            int64_t rc = (int64_t)sys_ipc_call_buf(
                ep, TCPIP_RECVFROM, tmp, req_len, arg1, 0);
            if (rc >= 0) {
                NevaTcpipUdpHeaderV1 hdr;
                memcpy(&hdr, tmp, sizeof(hdr));
                uint32_t copy = (uint32_t)rc;
                if (copy > len) copy = (uint32_t)len;
                if (copy > 0) memcpy(buf, tmp + sizeof(hdr), copy);
                fill_sockaddr_in(addr, addrlen, hdr.src_ip, hdr.src_port);
                return (long)copy;
            }
            if (rc == NEVA_STATUS_WOULD_BLOCK && !nonblock) {
                if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                    return -EINTR;
                }
                continue;
            }
            return tcpip_errno(rc);
        }
    }

    if (len == 0) return 0;
    size_t got = 0;
    int waitall = (flags & MSG_WAITALL) && !(flags & MSG_PEEK);
    uint64_t epoch = sys_signal_epoch();
    while (got < len) {
        uint32_t chunk = (len - got) > TCPIP_IPC_CHUNK
            ? TCPIP_IPC_CHUNK : (uint32_t)(len - got);
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_RECV, (uint8_t*)buf + got, chunk, arg1, 0);
        if (rc > 0) {
            got += (size_t)rc;
            if ((flags & MSG_PEEK) || got >= len || (!waitall && (size_t)rc < chunk)) break;
            continue;
        }
        if (rc == 0) break;
        if (rc == NEVA_STATUS_WOULD_BLOCK) {
            if (got > 0 && !waitall) break;
            if (nonblock) {
                if (got > 0) break;
                return -EAGAIN;
            }
            if (tcpip_wait_event(silt_sys_now_ns() + 500000000ULL, epoch) < 0) {
                return got > 0 ? (long)got : -EINTR;
            }
            continue;
        }
        if (got > 0) break;
        return tcpip_errno(rc);
    }
    return (long)got;
}

static int is_passable_fd(const SiltSysDesc* t) {
    if (!t || !t->handle) return 0;
    if ((t->kind == SILT_SYS_SOCKETPAIR || t->kind == SILT_SYS_EVENTFD)
        && !t->aux_handle) {
        return 0;
    }
    return t->kind == SILT_SYS_SHM
        || t->kind == SILT_SYS_FILE
        || t->kind == SILT_SYS_PIPE_READ
        || t->kind == SILT_SYS_PIPE_WRITE
        || t->kind == SILT_SYS_PTY_MASTER
        || t->kind == SILT_SYS_PTY_SLAVE
        || t->kind == SILT_SYS_SOCKETPAIR
        || t->kind == SILT_SYS_EVENTFD
        || t->kind == SILT_SYS_DRM_PRIME;
}

static uint64_t pack_fd_tag(const SiltSysDesc* target, uint64_t* out_tag2,
                            uint32_t* out_h2) {
    uint64_t kind = (uint64_t)(target->kind & 0x7FU);
    uint64_t st = (uint64_t)((uint32_t)(target->status_flags
                                        & (O_ACCMODE | O_NONBLOCK | O_APPEND))
                             & 0xFFFFU);
    if (target->kind == SILT_SYS_SOCKETPAIR || target->kind == SILT_SYS_EVENTFD) {
        *out_tag2 = (SILT_SCM_TAG_CONT_KIND << 56);
        *out_h2 = target->aux_handle;
        uint64_t aux = (target->kind == SILT_SYS_EVENTFD)
            ? (target->aux_value & (uint64_t)EFD_SEMAPHORE) : 0ULL;
        return SILT_SCM_TAG_TWO_ITEMS | (kind << 56) | (st << 40) | aux;
    }
    *out_tag2 = 0;
    *out_h2 = 0;
    return (kind << 56) | (st << 40);
}

static int install_received_fd(uint32_t handle, uint64_t tag1, uint32_t h2,
                               uint64_t tag2, int cloexec) {
    SiltSysKind kind = (SiltSysKind)((tag1 >> 56) & 0x7FU);
    int raw_flags = (int)((tag1 >> 40) & 0xFFFFU);
    int accmode = raw_flags & O_ACCMODE;
    if (accmode != O_RDONLY && accmode != O_WRONLY && accmode != O_RDWR) {
        accmode = O_RDONLY;
    }
    int status_flags = accmode | (raw_flags & (O_NONBLOCK | O_APPEND));
    int two_items = (tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0;
    if (two_items && ((tag2 >> 56) & 0x7FU) != SILT_SCM_TAG_CONT_KIND) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    if (kind != SILT_SYS_SHM && kind != SILT_SYS_FILE
        && kind != SILT_SYS_PIPE_READ && kind != SILT_SYS_PIPE_WRITE
        && kind != SILT_SYS_PTY_MASTER && kind != SILT_SYS_PTY_SLAVE
        && kind != SILT_SYS_SOCKETPAIR && kind != SILT_SYS_EVENTFD
        && kind != SILT_SYS_DRM_PRIME) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    if (kind == SILT_SYS_SOCKETPAIR || kind == SILT_SYS_EVENTFD) {
        if (!two_items || !h2) {
            (void)sys_handle_close(handle);
            if (h2) (void)sys_handle_close(h2);
            return -1;
        }
    } else if (two_items || h2) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }

    uint64_t aux = 0;
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_TRANSFER;

    if (kind == SILT_SYS_SHM || kind == SILT_SYS_DRM_PRIME) {
        // Always query the kernel VMO unconditionally; never trust sender-supplied
        // size, access mode, or raw aux_handle values.
        NevaVmObjectInfoV1 vinfo = { 0 };
        if ((int64_t)sys_rpc(handle, VM_OBJECT_RPC_QUERY,
                             (uint64_t)(uintptr_t)&vinfo,
                             sizeof(vinfo)) != NEVA_STATUS_OK
            || vinfo.magic != NEVA_VM_OBJECT_INFO_MAGIC) {
            (void)sys_handle_close(handle);
            return -1;
        }
        aux = vinfo.size_bytes;
        if ((vinfo.max_prot & VM_PROT_WRITE) == 0U) {
            status_flags = (status_flags & ~O_ACCMODE) | O_RDONLY;
        }
        rights = ((status_flags & O_ACCMODE) == O_RDONLY)
            ? (HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER
               | HANDLE_RIGHT_INSPECT)
            : (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
               | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT);
    } else if (kind == SILT_SYS_PIPE_READ) {
        if ((int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0) < 0) {
            (void)sys_handle_close(handle);
            return -1;
        }
        status_flags = O_RDONLY | (status_flags & O_NONBLOCK);
        rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
    } else if (kind == SILT_SYS_PIPE_WRITE) {
        if ((int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0) < 0) {
            (void)sys_handle_close(handle);
            return -1;
        }
        status_flags = O_WRONLY | (status_flags & O_NONBLOCK);
        rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
    } else if (kind == SILT_SYS_SOCKETPAIR || kind == SILT_SYS_EVENTFD) {
        if ((int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0) < 0
            || (int64_t)sys_rpc(h2, BYTE_STREAM_RPC_QUERY, 0, 0) < 0) {
            (void)sys_handle_close(handle);
            (void)sys_handle_close(h2);
            return -1;
        }
        status_flags = O_RDWR | (status_flags & O_NONBLOCK);
        rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
        if (kind == SILT_SYS_EVENTFD) {
            aux = tag1 & (uint64_t)EFD_SEMAPHORE;
        }
    } else if (kind == SILT_SYS_FILE) {
        NevaRemoteFileInfoV1 finfo = { 0 };
        if (silt_sys_query_file(handle, &finfo) < 0) {
            (void)sys_handle_close(handle);
            return -1;
        }
    } else if (kind == SILT_SYS_PTY_MASTER) {
        NevaServiceResult sres = sys_service_call(
            handle, PTY_MASTER_RPC_GET_SLAVE_ID, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (sres.status != NEVA_STATUS_OK || (int64_t)sres.value <= 0) {
            (void)sys_handle_close(handle);
            return -1;
        }
        aux = sres.value;
    } else if (kind == SILT_SYS_PTY_SLAVE) {
        NevaTtyMetadataV1 meta = { 0 };
        if (sys_service_call(
                handle, PTY_SLAVE_RPC_GET_METADATA, (uint64_t)(uintptr_t)&meta,
                0, 0, sizeof(meta), NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
            (void)sys_handle_close(handle);
            return -1;
        }
        aux = meta.terminal_id;
    }

    int d = silt_sys_desc_alloc(kind, handle, rights, status_flags, NULL);
    if (d < 0) {
        (void)sys_handle_close(handle);
        if (h2) (void)sys_handle_close(h2);
        return -1;
    }
    if (kind == SILT_SYS_PTY_MASTER || kind == SILT_SYS_PTY_SLAVE) {
        silt_sys_pty_record_identity(aux);
        g_silt_sys_descs[d].aux_value = aux;
    } else if (kind == SILT_SYS_SOCKETPAIR || kind == SILT_SYS_EVENTFD) {
        g_silt_sys_descs[d].aux_handle = h2;
        g_silt_sys_descs[d].aux_value = aux;
    } else {
        g_silt_sys_descs[d].aux_value = aux;
    }
    int fd = silt_sys_fd_alloc_from(d, 0, cloexec ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return -1; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

static struct cmsghdr* silt_cmsg_nxthdr(const struct msghdr* msg,
                                        struct cmsghdr* cmsg) {
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
    struct cmsghdr* next = CMSG_NXTHDR((struct msghdr*)(uintptr_t)msg, cmsg);
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    return next;
}

long silt_sys_sendmsg(int fd, const struct msghdr* msg, int flags) {
    if (!msg) return -EFAULT;
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (msg->msg_iovlen > 0 && !msg->msg_iov) return -EFAULT;
    if (d->kind == SILT_SYS_SOCKET) {
        if (msg->msg_iovlen == 0) {
            return silt_sys_sendto(fd, "", 0, flags,
                                   (const struct sockaddr*)msg->msg_name,
                                   msg->msg_namelen);
        }
        if (msg->msg_iovlen == 1) {
            return silt_sys_sendto(fd, msg->msg_iov[0].iov_base,
                                   msg->msg_iov[0].iov_len, flags,
                                   (const struct sockaddr*)msg->msg_name,
                                   msg->msg_namelen);
        }
        if (msg->msg_name) {
            uint8_t bounce[TCPIP_IPC_CHUNK];
            size_t total = 0;
            for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
                size_t l = msg->msg_iov[i].iov_len;
                if (l == 0) continue;
                if (!msg->msg_iov[i].iov_base) return -EFAULT;
                if (l > TCPIP_IPC_CHUNK - total) return -EMSGSIZE;
                memcpy(bounce + total, msg->msg_iov[i].iov_base, l);
                total += l;
            }
            return silt_sys_sendto(fd, bounce, total, flags,
                                   (const struct sockaddr*)msg->msg_name,
                                   msg->msg_namelen);
        }
        long total = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0) continue;
            long n = silt_sys_sendto(fd, msg->msg_iov[i].iov_base,
                                     msg->msg_iov[i].iov_len, flags, NULL, 0);
            if (n < 0) return total > 0 ? total : n;
            total += n;
            if ((size_t)n < msg->msg_iov[i].iov_len) break;
        }
        return total;
    }
    if (d->kind != SILT_SYS_SOCKETPAIR || !d->aux_handle) return -EPIPE;

    int pass_fds[SILT_SCM_RIGHTS_MAX];
    size_t pass_count = 0;
    if (msg->msg_controllen > 0) {
        if (!msg->msg_control) return -EFAULT;
        const uint8_t* ctrl_start = (const uint8_t*)msg->msg_control;
        const uint8_t* ctrl_end = ctrl_start + msg->msg_controllen;
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
             cmsg != NULL;
             cmsg = silt_cmsg_nxthdr(msg, cmsg)) {
            const uint8_t* cmsg_ptr = (const uint8_t*)cmsg;
            if (cmsg_ptr < ctrl_start || cmsg_ptr > ctrl_end
                || (size_t)(ctrl_end - cmsg_ptr) < sizeof(struct cmsghdr)) {
                return -EINVAL;
            }
            if (cmsg->cmsg_len < CMSG_LEN(0)
                || cmsg->cmsg_len > (size_t)(ctrl_end - cmsg_ptr)) {
                return -EINVAL;
            }
            if (cmsg->cmsg_level == SOL_SOCKET
                && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
                if ((data_len % sizeof(int)) != 0) return -EINVAL;
                size_t nfds = data_len / sizeof(int);
                if (nfds > SILT_SCM_RIGHTS_MAX - pass_count) return -EINVAL;
                if (data_len > 0) {
                    memcpy(pass_fds + pass_count, CMSG_DATA(cmsg), data_len);
                    pass_count += nfds;
                }
            } else {
                return -ENOTSUP;
            }
        }
    }

    size_t total_iov_len = 0;
    if (msg->msg_iovlen > 0) {
        if (!msg->msg_iov) return -EFAULT;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            total_iov_len += msg->msg_iov[i].iov_len;
        }
    }
    SiltSysDesc* pass_descs[SILT_SCM_RIGHTS_MAX];
    for (size_t i = 0; i < pass_count; i++) {
        SiltSysDesc* t = silt_sys_fd_get(pass_fds[i], NULL);
        if (!is_passable_fd(t)) return -EBADF;
        pass_descs[i] = t;
    }
    uint32_t handle_rpc = total_iov_len > 0
        ? BYTE_STREAM_RPC_STAGE_HANDLE : BYTE_STREAM_RPC_SEND_HANDLE;
    for (size_t i = 0; i < pass_count; i++) {
        SiltSysDesc* t = pass_descs[i];
        uint64_t tag2 = 0;
        uint32_t h2 = 0;
        uint64_t tag1 = pack_fd_tag(t, &tag2, &h2);
        int64_t rc = (int64_t)sys_rpc(
            d->aux_handle, handle_rpc, t->handle, tag1);
        if (rc != NEVA_STATUS_OK) {
            if (handle_rpc == BYTE_STREAM_RPC_STAGE_HANDLE) {
                (void)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
            }
            if (rc == NEVA_STATUS_PEER_CLOSED && (flags & MSG_NOSIGNAL) == 0) {
                (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
            }
            return -silt_sys_status_errno((NevaStatus)rc);
        }
        if ((tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0) {
            rc = (int64_t)sys_rpc(
                d->aux_handle, handle_rpc, h2, tag2);
            if (rc != NEVA_STATUS_OK) {
                if (handle_rpc == BYTE_STREAM_RPC_STAGE_HANDLE) {
                    (void)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
                }
                if (rc == NEVA_STATUS_PEER_CLOSED && (flags & MSG_NOSIGNAL) == 0) {
                    (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
                }
                return -silt_sys_status_errno((NevaStatus)rc);
            }
        }
    }
    if (total_iov_len == 0) return 0;

    long total = 0;
    int st_flags = d->status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    int wr_mode = (flags & MSG_NOSIGNAL) ? 2 : 1;
    if (msg->msg_iovlen > 1 && total_iov_len <= 4096U) {
        uint8_t bounce[4096];
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0) continue;
            memcpy(bounce + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
            off += msg->msg_iov[i].iov_len;
        }
        long n = silt_sys_stream_io(d->aux_handle, st_flags, bounce, off, wr_mode);
        if (n <= 0 && pass_count > 0) {
            (void)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
        }
        return n;
    }
    for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        long n = silt_sys_stream_io(
            d->aux_handle, st_flags, msg->msg_iov[i].iov_base,
            msg->msg_iov[i].iov_len, wr_mode);
        if (n < 0) {
            if (total > 0) return total;
            if (pass_count > 0) {
                (void)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
            }
            return n;
        }
        total += n;
        if ((size_t)n < msg->msg_iov[i].iov_len) break;
    }
    if (total <= 0 && pass_count > 0) {
        (void)sys_rpc(d->aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
    }
    return total;
}

long silt_sys_recvmsg(int fd, struct msghdr* msg, int flags) {
    if (!msg) return -EFAULT;
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    msg->msg_flags = 0;
    if (d->kind == SILT_SYS_SOCKET) {
        if (msg->msg_control) msg->msg_controllen = 0;
        struct sockaddr* name = (struct sockaddr*)msg->msg_name;
        socklen_t namelen = name ? msg->msg_namelen : 0;
        socklen_t* plen = name ? &namelen : NULL;
        if (msg->msg_iovlen == 0) {
            long rc = silt_sys_recvfrom(fd, "", 0, flags, name, plen);
            if (rc >= 0 && name) msg->msg_namelen = namelen;
            return rc;
        }
        if (msg->msg_iovlen == 1) {
            long rc = silt_sys_recvfrom(fd, msg->msg_iov[0].iov_base,
                                        msg->msg_iov[0].iov_len, flags,
                                        name, plen);
            if (rc >= 0 && name) msg->msg_namelen = namelen;
            return rc;
        }
        size_t cap = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            size_t l = msg->msg_iov[i].iov_len;
            if (l > TCPIP_IPC_CHUNK - cap) {
                cap = TCPIP_IPC_CHUNK;
                break;
            }
            cap += l;
        }
        uint8_t bounce[TCPIP_IPC_CHUNK];
        long rc = silt_sys_recvfrom(fd, bounce, cap, flags, name, plen);
        if (rc < 0) return rc;
        if (name) msg->msg_namelen = namelen;
        size_t left = (size_t)rc;
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen && left > 0; i++) {
            size_t l = msg->msg_iov[i].iov_len;
            if (l == 0) continue;
            size_t copy = left < l ? left : l;
            memcpy(msg->msg_iov[i].iov_base, bounce + off, copy);
            off += copy;
            left -= copy;
        }
        return rc;
    }
    if (d->kind != SILT_SYS_SOCKETPAIR || !d->handle) return -ENOTCONN;

    long total = 0;
    int64_t last_q = -1;
    int st_flags = d->status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        int io_flags = total > 0 ? (st_flags | O_NONBLOCK) : st_flags;
        long n = silt_sys_stream_io(
            d->handle, io_flags, msg->msg_iov[i].iov_base,
            msg->msg_iov[i].iov_len, 0);
        if (n < 0) {
            if (total > 0) break;
            return n;
        }
        total += n;
        if (n == 0 || (size_t)n < msg->msg_iov[i].iov_len) break;
        // Only query for handle boundary if another iovec remains (SILT-C14).
        if (i + 1U < (size_t)msg->msg_iovlen) {
            int64_t mid_q = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
            last_q = mid_q;
            if (mid_q >= 0
                && ((uint64_t)mid_q & NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY) != 0) {
                break;
            }
        }
    }

    int64_t q = (last_q >= 0) ? last_q
        : (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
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
                d->handle, BYTE_STREAM_RPC_RECV_HANDLE,
                (uint64_t)(uintptr_t)&tag1, 0);
            if (h1 <= 0) break;
            uint32_t h2 = 0;
            uint64_t tag2 = 0;
            if ((tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0) {
                int64_t r2 = (int64_t)sys_rpc(
                    d->handle, BYTE_STREAM_RPC_RECV_HANDLE,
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
            int nfd = install_received_fd(
                (uint32_t)h1, tag1, h2, tag2, (flags & MSG_CMSG_CLOEXEC) != 0);
            if (nfd >= 0) recvd[rcount++] = nfd;
        }
        if (rcount > 0 && msg->msg_control && msg->msg_controllen >= CMSG_LEN(0)) {
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(rcount * sizeof(int));
            memcpy(CMSG_DATA(cmsg), recvd, rcount * sizeof(int));
            msg->msg_controllen = (socklen_t)CMSG_SPACE(rcount * sizeof(int));
        } else if (msg->msg_control) {
            msg->msg_controllen = 0;
        }
    } else if (msg->msg_control) {
        msg->msg_controllen = 0;
    }
    return total;
}

long silt_sys_shutdown(int fd, int how) {
    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_SOCKET && d->kind != SILT_SYS_SOCKETPAIR) return -ENOTSOCK;
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) return -EINVAL;
    if (d->kind == SILT_SYS_SOCKETPAIR) {
        if ((how == SHUT_RD || how == SHUT_RDWR) && d->handle) {
            (void)sys_handle_close(d->handle);
            d->handle = 0;
        }
        if ((how == SHUT_WR || how == SHUT_RDWR) && d->aux_handle) {
            (void)sys_handle_close(d->aux_handle);
            d->aux_handle = 0;
        }
        return 0;
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_SHUTDOWN, (uint64_t)d->handle, (uint64_t)how, 0);
    return tcpip_errno(rc);
}
