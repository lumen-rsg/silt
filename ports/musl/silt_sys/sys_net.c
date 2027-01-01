#include "silt_sys_internal.h"

#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/un.h>

#define TCPIP_IPC_CHUNK 4000U
#define SILT_SOCK_FLAG_IPV6    1U
#define SILT_SCM_RIGHTS_MAX    28U
#define SILT_UNIX_BIND_MAX     64U
#define SILT_UNIX_PENDING_MAX  64U
#define SILT_SCM_TAG_TWO_ITEMS (1ULL << 63)
#define SILT_SCM_TAG_CONT_KIND 0x7FULL
#define SILT_UNIX_TAG_VALID    (1ULL << 63)
#define SILT_UNIX_TAG_S2C      (1ULL << 62)
#define SILT_UNIX_TAG_ID_MASK  ((1ULL << 62) - 1ULL)
#define SILT_UNIX_FRAME_MAGIC  0x314D4744U // "DGM1"
#define SILT_UNIX_DGRAM_MAGIC  0x31474455U // "UDG1"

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

#ifndef TCPIP_OPT_ERROR
#define TCPIP_OPT_ERROR 4U
#endif
#ifndef TCPIP_GETSTATE_FLAG_CLEAR_ERROR
#define TCPIP_GETSTATE_FLAG_CLEAR_ERROR 1U
#endif
#ifndef TCPIP_ADDR6_FLAG_LINK_LOCAL
#define TCPIP_ADDR6_FLAG_LINK_LOCAL (1U << 0)
#define TCPIP_ADDR6_FLAG_GLOBAL     (1U << 1)
#endif

#ifndef IPV6_V6ONLY
#define IPV6_V6ONLY 26
#endif

#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#define SILT_NETLINK_ROUTE 0
#define SILT_NLM_F_MULTI   2U
#define SILT_NLMSG_ERROR   2U
#define SILT_NLMSG_DONE    3U
#define SILT_RTM_NEWLINK   16U
#define SILT_RTM_GETLINK   18U
#define SILT_RTM_NEWADDR   20U
#define SILT_RTM_GETADDR   22U
#define SILT_IFLA_ADDRESS   1U
#define SILT_IFLA_BROADCAST 2U
#define SILT_IFLA_IFNAME    3U
#define SILT_IFA_ADDRESS    1U
#define SILT_IFA_LOCAL      2U
#define SILT_IFA_LABEL      3U
#define SILT_IFA_BROADCAST  4U
#define SILT_ARPHRD_ETHER    1U
#define SILT_ARPHRD_LOOPBACK 772U
#define SILT_RT_SCOPE_UNIVERSE 0U
#define SILT_RT_SCOPE_LINK     253U
#define SILT_RT_SCOPE_HOST     254U
#define SILT_IFA_F_PERMANENT   0x80U

typedef struct {
    uint8_t  addr[16];
    uint16_t port;
    uint16_t data_len;
    uint32_t scope_id;
} TcpipAddr6V1;

_Static_assert(sizeof(TcpipAddr6V1) == 24, "TcpipAddr6V1 layout");

typedef struct {
    uint8_t  link_local[16];
    uint8_t  global[16];
    uint32_t flags;
} TcpipAddr6InfoV1;

_Static_assert(sizeof(TcpipAddr6InfoV1) == 36, "TcpipAddr6InfoV1 layout");

typedef struct {
    uint32_t magic;
    uint32_t payload_len;
} SiltUnixFrameHdr;

_Static_assert(sizeof(SiltUnixFrameHdr) == 8, "SiltUnixFrameHdr layout");

typedef struct {
    uint32_t magic;
    uint32_t payload_len;
    uint16_t sender_len;
    uint8_t  sender_abstract;
    uint8_t  reserved;
} SiltUnixDgramHdr;

_Static_assert(sizeof(SiltUnixDgramHdr) == 12, "SiltUnixDgramHdr layout");

typedef struct {
    sa_family_t nl_family;
    uint16_t    nl_pad;
    uint32_t    nl_pid;
    uint32_t    nl_groups;
} SiltSockaddrNl;

_Static_assert(sizeof(SiltSockaddrNl) == 12, "SiltSockaddrNl layout");

typedef struct {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
} SiltNlMsgHdr;

_Static_assert(sizeof(SiltNlMsgHdr) == 16, "SiltNlMsgHdr layout");

typedef struct {
    uint8_t  ifi_family;
    uint8_t  ifi_pad;
    uint16_t ifi_type;
    int32_t  ifi_index;
    uint32_t ifi_flags;
    uint32_t ifi_change;
} SiltIfInfoMsg;

_Static_assert(sizeof(SiltIfInfoMsg) == 16, "SiltIfInfoMsg layout");

typedef struct {
    uint8_t  ifa_family;
    uint8_t  ifa_prefixlen;
    uint8_t  ifa_flags;
    uint8_t  ifa_scope;
    uint32_t ifa_index;
} SiltIfAddrMsg;

_Static_assert(sizeof(SiltIfAddrMsg) == 8, "SiltIfAddrMsg layout");

typedef struct {
    uint16_t rta_len;
    uint16_t rta_type;
} SiltRtAttr;

_Static_assert(sizeof(SiltRtAttr) == 4, "SiltRtAttr layout");

typedef struct {
    int is_abstract;
    char path[NEVA_FS_PATH_MAX + 1U];
    size_t path_len;
} SiltUnixAddr;

typedef struct {
    int active;
    uint32_t owner_pid;
    uint32_t handle;
    uint64_t lo;
    uint64_t hi;
} SiltUnixBindEntry;

typedef struct {
    int active;
    uint32_t listen_handle;
    uint64_t conn_id;
    uint32_t c2s_r;
    uint32_t s2c_w;
    uint64_t seq;
} SiltUnixPendingConn;

static SiltUnixBindEntry g_unix_binds[SILT_UNIX_BIND_MAX];
static SiltUnixPendingConn g_unix_pending[SILT_UNIX_PENDING_MAX];
static uint32_t g_tcpip_ep;
static volatile uint32_t g_tcpip_wait_event;
static SiltSysLock g_net_bind_lock;
static SiltSysLock g_unix_connect_lock;
static SiltSysLock g_unix_accept_lock;
static volatile uint64_t g_unix_conn_seq;
static uint64_t g_unix_pending_seq;

static inline uint64_t timeo_us_to_ns(uint64_t us) {
    if (us == 0ULL) return 0ULL;
    if (us > UINT64_MAX / 1000ULL) return UINT64_MAX;
    return us * 1000ULL;
}

static inline uint64_t timeo_compute_deadline(uint64_t timeout_ns) {
    if (timeout_ns == 0ULL) return NEVA_DEADLINE_INFINITE;
    uint64_t now = silt_sys_now_ns();
    if (timeout_ns >= UINT64_MAX - now) return NEVA_DEADLINE_INFINITE;
    return now + timeout_ns;
}

static inline uint64_t timeo_step_deadline(uint64_t overall_deadline,
                                           uint64_t step_ns) {
    uint64_t now = silt_sys_now_ns();
    uint64_t step = (step_ns >= UINT64_MAX - now) ? UINT64_MAX : (now + step_ns);
    return (overall_deadline != NEVA_DEADLINE_INFINITE && overall_deadline < step)
        ? overall_deadline : step;
}

void silt_sys_net_after_fork_child(void) {
    silt_sys_lock_reset(&g_net_bind_lock);
    silt_sys_lock_reset(&g_unix_connect_lock);
    silt_sys_lock_reset(&g_unix_accept_lock);
    __atomic_store_n(&g_unix_conn_seq, 0ULL, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
        if (g_unix_pending[i].active) {
            if (g_unix_pending[i].c2s_r) {
                (void)sys_handle_close(g_unix_pending[i].c2s_r);
            }
            if (g_unix_pending[i].s2c_w) {
                (void)sys_handle_close(g_unix_pending[i].s2c_w);
            }
            g_unix_pending[i] = (SiltUnixPendingConn){ 0 };
        }
    }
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
    if (mask & TCPIP_READY_HUP) {
        rev |= POLLHUP;
#ifdef POLLRDHUP
        if (events & POLLRDHUP) rev |= POLLRDHUP;
#endif
    }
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

long silt_sys_socket_read_id_timeout(int sock_id, int status_flags, void* buf,
                                     size_t len, uint64_t timeout_ns) {
    uint32_t ep = tcpip_endpoint();
    if (!ep || sock_id < 0) return -EBADF;
    if (len == 0) return 0;
    size_t got = 0;
    uint64_t deadline = timeo_compute_deadline(timeout_ns);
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
            if (deadline != NEVA_DEADLINE_INFINITE
                && silt_sys_now_ns() >= deadline) {
                return -EAGAIN;
            }
            if (tcpip_wait_event(
                    timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
                return -EINTR;
            }
            continue;
        }
        if (got > 0) break;
        return tcpip_errno(rc);
    }
    return (long)got;
}

long silt_sys_socket_read_id(int sock_id, int status_flags, void* buf, size_t len) {
    return silt_sys_socket_read_id_timeout(sock_id, status_flags, buf, len, 0ULL);
}

long silt_sys_socket_write_id_timeout(int sock_id, int status_flags,
                                      const void* buf, size_t len,
                                      uint64_t timeout_ns) {
    uint32_t ep = tcpip_endpoint();
    if (!ep || sock_id < 0) return -EBADF;
    size_t sent = 0;
    uint64_t deadline = timeo_compute_deadline(timeout_ns);
    uint64_t epoch = sys_signal_epoch();
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > TCPIP_IPC_CHUNK) chunk = TCPIP_IPC_CHUNK;
        int64_t rc = (int64_t)tcpip_send(
            ep, sock_id, (const uint8_t*)buf + sent, (uint32_t)chunk);
        if (rc < 0) {
            if (sent > 0) break;
            if (rc == NEVA_STATUS_WOULD_BLOCK && (status_flags & O_NONBLOCK) == 0) {
                if (deadline != NEVA_DEADLINE_INFINITE
                    && silt_sys_now_ns() >= deadline) {
                    return -EAGAIN;
                }
                if (tcpip_wait_event(
                        timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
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

long silt_sys_socket_write_id(int sock_id, int status_flags, const void* buf,
                              size_t len) {
    return silt_sys_socket_write_id_timeout(sock_id, status_flags, buf, len, 0ULL);
}

static uint64_t unix_next_conn_id(void) {
    uint64_t cur = __atomic_load_n(&g_unix_conn_seq, __ATOMIC_RELAXED);
    if (__builtin_expect(cur == 0ULL, 0)) {
        uint64_t seed = 0ULL;
        if (silt_sys_getrandom(&seed, sizeof(seed), 0) != (long)sizeof(seed)
            || (seed & SILT_UNIX_TAG_ID_MASK) == 0ULL) {
            seed = ((uint64_t)(uint32_t)sys_getpid() << 32)
                ^ silt_sys_now_ns() ^ 0x9E3779B97F4A7C15ULL;
        }
        seed &= SILT_UNIX_TAG_ID_MASK;
        if (seed == 0ULL) seed = 1ULL;
        uint64_t expected = 0ULL;
        (void)__atomic_compare_exchange_n(
            &g_unix_conn_seq, &expected, seed, 0,
            __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    for (;;) {
        uint64_t id = __atomic_add_fetch(&g_unix_conn_seq, 1ULL, __ATOMIC_RELAXED)
            & SILT_UNIX_TAG_ID_MASK;
        if (id != 0ULL) return id;
    }
}

static int64_t unix_send_handle_retry(uint32_t listen_w, uint32_t handle,
                                      uint64_t tag) {
    for (unsigned attempt = 0; attempt < 64U; attempt++) {
        int64_t rc = (int64_t)sys_rpc(
            listen_w, BYTE_STREAM_RPC_SEND_HANDLE, handle, tag);
        if (rc != NEVA_STATUS_WOULD_BLOCK) return rc;
        sys_sleep(1);
    }
    return NEVA_STATUS_WOULD_BLOCK;
}

static int64_t unix_write_marker_retry(uint32_t listen_w) {
    uint8_t marker = 1U;
    for (unsigned attempt = 0; attempt < 64U; attempt++) {
        int64_t rc = (int64_t)sys_rpc(
            listen_w, BYTE_STREAM_RPC_WRITE,
            (uint64_t)(uintptr_t)&marker, 1);
        if (rc != NEVA_STATUS_WOULD_BLOCK) return rc;
        sys_sleep(1);
    }
    return NEVA_STATUS_WOULD_BLOCK;
}

static void unix_pending_purge_listener(uint32_t listen_handle) {
    if (!listen_handle) return;
    uint32_t to_close[SILT_UNIX_PENDING_MAX * 2U];
    size_t n_close = 0;
    silt_sys_lock(&g_unix_accept_lock);
    for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
        if (g_unix_pending[i].active
            && g_unix_pending[i].listen_handle == listen_handle) {
            if (g_unix_pending[i].c2s_r) to_close[n_close++] = g_unix_pending[i].c2s_r;
            if (g_unix_pending[i].s2c_w) to_close[n_close++] = g_unix_pending[i].s2c_w;
            g_unix_pending[i] = (SiltUnixPendingConn){ 0 };
        }
    }
    silt_sys_unlock(&g_unix_accept_lock);
    for (size_t i = 0; i < n_close; i++) {
        (void)sys_handle_close(to_close[i]);
    }
}

static int unix_pending_alloc_slot_locked(uint32_t listen_handle) {
    for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
        if (!g_unix_pending[i].active) return (int)i;
    }
    // Reap abandoned half-connections whose peer already closed before evicting.
    int reaped = -1;
    for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
        SiltUnixPendingConn* e = &g_unix_pending[i];
        if (!e->active || e->listen_handle != listen_handle) continue;
        uint32_t probe = e->c2s_r ? e->c2s_r : e->s2c_w;
        int64_t q = probe ? (int64_t)sys_rpc(probe, BYTE_STREAM_RPC_QUERY, 0, 0) : -1;
        if (q < 0 || ((uint64_t)q & NEVA_BYTE_STREAM_PEER_CLOSED) != 0ULL) {
            if (e->c2s_r) (void)sys_handle_close(e->c2s_r);
            if (e->s2c_w) (void)sys_handle_close(e->s2c_w);
            *e = (SiltUnixPendingConn){ 0 };
            if (reaped < 0) reaped = (int)i;
        }
    }
    if (reaped >= 0) return reaped;
    // Prefer evicting the oldest entry belonging to the same listener so a
    // burst on one listener cannot starve unrelated listeners in this process.
    int same_oldest = -1;
    uint32_t any_oldest = 0;
    for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
        if (g_unix_pending[i].seq < g_unix_pending[any_oldest].seq) {
            any_oldest = i;
        }
        if (g_unix_pending[i].listen_handle == listen_handle
            && (same_oldest < 0
                || g_unix_pending[i].seq < g_unix_pending[same_oldest].seq)) {
            same_oldest = (int)i;
        }
    }
    uint32_t victim = (same_oldest >= 0) ? (uint32_t)same_oldest : any_oldest;
    if (g_unix_pending[victim].c2s_r) (void)sys_handle_close(g_unix_pending[victim].c2s_r);
    if (g_unix_pending[victim].s2c_w) (void)sys_handle_close(g_unix_pending[victim].s2c_w);
    g_unix_pending[victim] = (SiltUnixPendingConn){ 0 };
    return (int)victim;
}

static int unix_accept_recv_pair(uint32_t listen_handle,
                                 uint32_t* c2s_out, uint32_t* s2c_out) {
    silt_sys_lock(&g_unix_accept_lock);
    for (unsigned steps = 0; steps < SILT_UNIX_PENDING_MAX * 2U + 4U; steps++) {
        uint64_t tag = 0;
        int64_t h = (int64_t)sys_rpc(
            listen_handle, BYTE_STREAM_RPC_RECV_HANDLE,
            (uint64_t)(uintptr_t)&tag, 0);
        if (h <= 0 || h > UINT32_MAX) {
            silt_sys_unlock(&g_unix_accept_lock);
            return -1;
        }
        uint32_t uh = (uint32_t)h;
        if ((tag & SILT_UNIX_TAG_VALID) == 0ULL) {
            // Backward-compatible pairing for untagged legacy clients (tag == 0).
            int match = -1;
            for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
                SiltUnixPendingConn* e = &g_unix_pending[i];
                if (e->active && e->listen_handle == listen_handle
                    && e->conn_id == 0ULL && e->c2s_r != 0U && e->s2c_w == 0U) {
                    match = (int)i;
                    break;
                }
            }
            if (match >= 0) {
                *c2s_out = g_unix_pending[match].c2s_r;
                *s2c_out = uh;
                g_unix_pending[match] = (SiltUnixPendingConn){ 0 };
                silt_sys_unlock(&g_unix_accept_lock);
                return 0;
            }
            int slot = unix_pending_alloc_slot_locked(listen_handle);
            g_unix_pending[slot] = (SiltUnixPendingConn){
                .active = 1,
                .listen_handle = listen_handle,
                .conn_id = 0ULL,
                .c2s_r = uh,
                .s2c_w = 0U,
                .seq = ++g_unix_pending_seq,
            };
            continue;
        }

        uint64_t conn_id = tag & SILT_UNIX_TAG_ID_MASK;
        int is_s2c = (tag & SILT_UNIX_TAG_S2C) != 0ULL;
        if (conn_id == 0ULL) {
            (void)sys_handle_close(uh);
            continue;
        }
        int match = -1;
        for (uint32_t i = 0; i < SILT_UNIX_PENDING_MAX; i++) {
            SiltUnixPendingConn* e = &g_unix_pending[i];
            if (e->active && e->listen_handle == listen_handle
                && e->conn_id == conn_id) {
                match = (int)i;
                break;
            }
        }
        if (match >= 0) {
            SiltUnixPendingConn* e = &g_unix_pending[match];
            if (is_s2c && e->c2s_r != 0U && e->s2c_w == 0U) {
                *c2s_out = e->c2s_r;
                *s2c_out = uh;
                *e = (SiltUnixPendingConn){ 0 };
                silt_sys_unlock(&g_unix_accept_lock);
                return 0;
            }
            if (!is_s2c && e->s2c_w != 0U && e->c2s_r == 0U) {
                *c2s_out = uh;
                *s2c_out = e->s2c_w;
                *e = (SiltUnixPendingConn){ 0 };
                silt_sys_unlock(&g_unix_accept_lock);
                return 0;
            }
            (void)sys_handle_close(uh);
            continue;
        }
        int slot = unix_pending_alloc_slot_locked(listen_handle);
        g_unix_pending[slot] = (SiltUnixPendingConn){
            .active = 1,
            .listen_handle = listen_handle,
            .conn_id = conn_id,
            .c2s_r = is_s2c ? 0U : uh,
            .s2c_w = is_s2c ? uh : 0U,
            .seq = ++g_unix_pending_seq,
        };
    }
    silt_sys_unlock(&g_unix_accept_lock);
    return -1;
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

static void unix_unregister_bind_handle(uint32_t handle) {
    if (!handle) return;
    uint32_t pid = (uint32_t)sys_getpid();
    uint32_t ep = tcpip_endpoint();
    uint64_t lo = 0, hi = 0;
    int unregister = 0;
    silt_sys_lock(&g_net_bind_lock);
    for (uint32_t i = 0; i < SILT_UNIX_BIND_MAX; i++) {
        if (g_unix_binds[i].active && g_unix_binds[i].handle == handle) {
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
}

void silt_sys_unix_close_listener(SiltSysDesc* d) {
    if (!d || !d->handle) return;
    unix_unregister_bind_handle(d->handle);
    unix_pending_purge_listener(d->handle);
    (void)sys_handle_close(d->handle);
}

void silt_sys_unix_close_dgram(SiltSysDesc* d) {
    if (!d) return;
    if (d->handle) {
        unix_unregister_bind_handle(d->handle);
        (void)sys_handle_close(d->handle);
    }
    if (d->aux_handle) {
        (void)sys_handle_close(d->aux_handle);
    }
}

void silt_sys_netlink_close(SiltSysDesc* d) {
    if (!d) return;
    if (d->proc_buf) {
        free(d->proc_buf);
        d->proc_buf = NULL;
    }
    d->proc_len = 0;
    d->proc_cap = 0;
    d->offset = 0;
}

static uint64_t fmix64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xFF51AFD7ED558CCDULL;
    k ^= k >> 33;
    k *= 0xC4CEB9FE1A85EC53ULL;
    k ^= k >> 33;
    return k;
}

static void unix_abstract_cookie(const char* name, size_t len, uint64_t cookie[2]) {
    uint64_t h1 = 0x4142535452414354ULL ^ ((uint64_t)len * 0x9E3779B97F4A7C15ULL);
    uint64_t h2 = 0x554E495841425332ULL ^ ((uint64_t)len * 0xBF58476D1CE4E5B9ULL);
    for (size_t i = 0; i < len; i++) {
        uint8_t b = (uint8_t)name[i];
        h1 ^= b;
        h1 *= 1099511628211ULL;
        h2 = (h2 * 6364136223846793005ULL) ^ ((uint64_t)b + 0x9E3779B97F4A7C15ULL);
    }
    h1 = fmix64(h1);
    h2 = fmix64(h2);
    if (h1 == 0 && h2 == 0) h1 = 1ULL;
    cookie[0] = h1;
    cookie[1] = h2;
}

static int parse_unix_addr_ex(const struct sockaddr* addr, socklen_t addrlen,
                              SiltUnixAddr* out) {
    if (!addr) return -EFAULT;
    if (addrlen < sizeof(sa_family_t) + 1U
        || addrlen > sizeof(struct sockaddr_un)) {
        return -EINVAL;
    }
    const struct sockaddr_un* un = (const struct sockaddr_un*)addr;
    if (un->sun_family != AF_UNIX) return -EAFNOSUPPORT;
    size_t max_len = addrlen - offsetof(struct sockaddr_un, sun_path);
    if (max_len == 0U) return -EINVAL;
    memset(out, 0, sizeof(*out));
    if (un->sun_path[0] == '\0') {
        if (max_len <= 1U) return -EINVAL;
        out->is_abstract = 1;
        out->path_len = max_len;
        memcpy(out->path, un->sun_path, max_len);
        out->path[max_len] = '\0';
        return 0;
    }
    size_t len = 0;
    while (len < max_len && un->sun_path[len] != '\0') len++;
    if (len == 0U) return -EINVAL;
    char raw[sizeof(un->sun_path) + 1U];
    memcpy(raw, un->sun_path, len);
    raw[len] = '\0';
    int rc = silt_sys_normalize_path(raw, out->path);
    if (rc < 0) return rc;
    out->is_abstract = 0;
    out->path_len = strlen(out->path);
    return 0;
}

static int unix_rendezvous_lookup(const SiltUnixAddr* ua, uint32_t* writer_out) {
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    uint64_t cookie[2] = { 0, 0 };
    if (ua->is_abstract) {
        unix_abstract_cookie(ua->path, ua->path_len, cookie);
    } else {
        int mfd = (int)silt_sys_openat(AT_FDCWD, ua->path, O_RDONLY, 0);
        if (mfd < 0) return mfd;
        long rlen = silt_sys_read(mfd, cookie, sizeof(cookie));
        (void)silt_sys_close(mfd);
        if (rlen != (long)sizeof(cookie)) return -ECONNREFUSED;
    }
    uint32_t h = NEVA_INVALID_HANDLE;
    int64_t look = (int64_t)sys_ipc_call_handle(
        ep, TCPIP_RENDEZVOUS_LOOKUP, cookie[0], cookie[1], 0, &h);
    if (look != NEVA_STATUS_OK || !h) return -ECONNREFUSED;
    *writer_out = h;
    return 0;
}

static int unix_rendezvous_bind(const SiltUnixAddr* ua, uint32_t* reader_out,
                                uint64_t cookie_out[2]) {
    uint32_t ep = tcpip_endpoint();
    if (!ep) return -EACCES;
    uint64_t cookie[2] = { 0, 0 };
    int mfd = -1;
    if (ua->is_abstract) {
        unix_abstract_cookie(ua->path, ua->path_len, cookie);
        uint32_t probe = NEVA_INVALID_HANDLE;
        int64_t look = (int64_t)sys_ipc_call_handle(
            ep, TCPIP_RENDEZVOUS_LOOKUP, cookie[0], cookie[1], 0, &probe);
        if (look == NEVA_STATUS_OK && probe) {
            (void)sys_handle_close(probe);
            return -EADDRINUSE;
        }
    } else {
        if (silt_sys_getrandom(cookie, sizeof(cookie), 0) != (long)sizeof(cookie)
            || (cookie[0] == 0 && cookie[1] == 0)) {
            return -EIO;
        }
        mfd = (int)silt_sys_openat(AT_FDCWD, ua->path, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (mfd < 0) return mfd == -EEXIST ? -EADDRINUSE : mfd;
    }
    uint32_t rx = 0, tx = 0;
    if (sys_byte_stream_create(&rx, &tx) != NEVA_STATUS_OK) {
        if (mfd >= 0) {
            (void)silt_sys_close(mfd);
            (void)silt_sys_unlinkat(AT_FDCWD, ua->path, 0);
        }
        return -ENOMEM;
    }
    int64_t reg = (int64_t)sys_ipc_call(
        ep, TCPIP_RENDEZVOUS_REGISTER, cookie[0], cookie[1], tx);
    (void)sys_handle_close(tx);
    long wrc = (reg == NEVA_STATUS_OK)
        ? (mfd >= 0 ? silt_sys_write(mfd, cookie, sizeof(cookie)) : (long)sizeof(cookie))
        : -1;
    if (reg != NEVA_STATUS_OK || wrc != (long)sizeof(cookie)) {
        if (reg == NEVA_STATUS_OK) {
            (void)sys_ipc_call(ep, TCPIP_RENDEZVOUS_UNREGISTER, cookie[0], cookie[1], 0);
        }
        (void)sys_handle_close(rx);
        if (mfd >= 0) {
            (void)silt_sys_close(mfd);
            (void)silt_sys_unlinkat(AT_FDCWD, ua->path, 0);
        }
        return reg == NEVA_STATUS_ALREADY_EXISTS ? -EADDRINUSE : -EIO;
    }
    if (mfd >= 0) (void)silt_sys_close(mfd);
    *reader_out = rx;
    cookie_out[0] = cookie[0];
    cookie_out[1] = cookie[1];
    return 0;
}

static long stream_read_exact(uint32_t handle, int status_flags, void* buf,
                              size_t len, uint64_t timeout_ns) {
    size_t got = 0;
    uint8_t* out = (uint8_t*)buf;
    while (got < len) {
        int st = (got > 0) ? (status_flags & ~O_NONBLOCK) : status_flags;
        long r = silt_sys_stream_io_timeout(
            handle, st, out + got, len - got, 0, got == 0 ? timeout_ns : 0ULL);
        if (r < 0) return got > 0 ? (long)got : r;
        if (r == 0) return (long)got;
        got += (size_t)r;
    }
    return (long)got;
}

static void stream_drain_exact(uint32_t handle, size_t nbytes) {
    uint8_t scratch[256];
    while (nbytes > 0U) {
        size_t step = nbytes < sizeof(scratch) ? nbytes : sizeof(scratch);
        long r = silt_sys_stream_io_timeout(handle, 0, scratch, step, 0, 0ULL);
        if (r <= 0) break;
        nbytes -= (size_t)r;
    }
}

static long stream_write_exact(uint32_t handle, int status_flags,
                               const void* buf, size_t len, int wr_mode,
                               uint64_t timeout_ns) {
    size_t sent = 0;
    const uint8_t* in = (const uint8_t*)buf;
    while (sent < len) {
        int st = (sent > 0) ? (status_flags & ~O_NONBLOCK) : status_flags;
        long w = silt_sys_stream_io_timeout(
            handle, st, (void*)(uintptr_t)(in + sent), len - sent,
            wr_mode, sent == 0 ? timeout_ns : 0ULL);
        if (w < 0) return w;
        if (w == 0) return -EPIPE;
        sent += (size_t)w;
    }
    return (long)sent;
}

static long unix_framed_send(uint32_t tx_handle, int status_flags,
                             const void* buf, size_t len, int wr_mode,
                             uint64_t timeout_ns) {
    if (len > NEVA_BYTE_STREAM_CAPACITY - sizeof(SiltUnixFrameHdr)) {
        return -EMSGSIZE;
    }
    SiltUnixFrameHdr hdr = {
        .magic = SILT_UNIX_FRAME_MAGIC,
        .payload_len = (uint32_t)len,
    };
    size_t total = sizeof(hdr) + len;
    uint8_t stack_buf[4096];
    uint8_t* heap_buf = NULL;
    uint8_t* pkt = stack_buf;
    if (total > sizeof(stack_buf)) {
        heap_buf = (uint8_t*)malloc(total);
        if (!heap_buf) return -ENOMEM;
        pkt = heap_buf;
    }
    memcpy(pkt, &hdr, sizeof(hdr));
    if (len > 0U) memcpy(pkt + sizeof(hdr), buf, len);
    long w = stream_write_exact(tx_handle, status_flags, pkt, total, wr_mode, timeout_ns);
    free(heap_buf);
    if (w < 0) return w;
    return (long)len;
}

static long unix_framed_recv(uint32_t rx_handle, int status_flags,
                             void* buf, size_t len, int flags,
                             int* truncated_out, uint64_t timeout_ns) {
    if (truncated_out) *truncated_out = 0;
    SiltUnixFrameHdr hdr = { 0 };
    long hr = stream_read_exact(rx_handle, status_flags, &hdr, sizeof(hdr), timeout_ns);
    if (hr <= 0) return hr;
    if ((size_t)hr < sizeof(hdr) || hdr.magic != SILT_UNIX_FRAME_MAGIC) return -EIO;
    size_t plen = hdr.payload_len;
    size_t copy = plen < len ? plen : len;
    if (copy > 0U) {
        long dr = stream_read_exact(rx_handle, 0, buf, copy, 0ULL);
        if (dr < 0) return dr;
    }
    if (plen > copy) {
        stream_drain_exact(rx_handle, plen - copy);
        if (truncated_out) *truncated_out = 1;
    }
    return (flags & MSG_TRUNC) ? (long)plen : (long)copy;
}

long silt_sys_unix_seqpacket_io(SiltSysDesc* d, void* buf, size_t len, int writing) {
    silt_sys_lock(&g_silt_fd_lock);
    uint32_t rx = d->handle;
    uint32_t tx = d->aux_handle;
    int status_flags = d->status_flags;
    uint64_t rcv_us = d->rcv_timeo_us;
    uint64_t snd_us = d->snd_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);
    if (writing) {
        if (!tx) return -EPIPE;
        return unix_framed_send(tx, status_flags, buf, len, 1, timeo_us_to_ns(snd_us));
    }
    if (!rx) return 0;
    return unix_framed_recv(rx, status_flags, buf, len, 0, NULL, timeo_us_to_ns(rcv_us));
}

static long unix_dgram_send_packet(SiltSysDesc* d, const void* buf, size_t len,
                                   int flags, const struct sockaddr* addr,
                                   socklen_t addrlen) {
    uint32_t dest_w = 0;
    int close_dest = 0;
    char sender_path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    size_t sender_len = 0;
    uint8_t sender_abstract = 0;

    silt_sys_lock(&g_silt_fd_lock);
    uint32_t connected_w = d->aux_handle;
    int status_flags = d->status_flags;
    uint64_t snd_us = d->snd_timeo_us;
    if (d->path_len > 0U) {
        sender_len = d->path_len;
        if (sender_len > sizeof(sender_path)) sender_len = sizeof(sender_path);
        memcpy(sender_path, d->path, sender_len);
        sender_abstract = (d->sock_opts & SILT_SOCK_OPT_ABSTRACT) ? 1U : 0U;
    }
    silt_sys_unlock(&g_silt_fd_lock);

    if (addr) {
        SiltUnixAddr ua;
        int rc = parse_unix_addr_ex(addr, addrlen, &ua);
        if (rc < 0) return rc;
        rc = unix_rendezvous_lookup(&ua, &dest_w);
        if (rc < 0) return rc;
        close_dest = 1;
    } else if (connected_w) {
        dest_w = connected_w;
    } else {
        return -EDESTADDRREQ;
    }

    if (sender_len > NEVA_BYTE_STREAM_CAPACITY - sizeof(SiltUnixDgramHdr)
        || len > NEVA_BYTE_STREAM_CAPACITY - sizeof(SiltUnixDgramHdr) - sender_len) {
        if (close_dest) (void)sys_handle_close(dest_w);
        return -EMSGSIZE;
    }
    size_t total = sizeof(SiltUnixDgramHdr) + sender_len + len;
    SiltUnixDgramHdr hdr = {
        .magic = SILT_UNIX_DGRAM_MAGIC,
        .payload_len = (uint32_t)len,
        .sender_len = (uint16_t)sender_len,
        .sender_abstract = sender_abstract,
        .reserved = 0,
    };
    uint8_t stack_buf[4096];
    uint8_t* heap_buf = NULL;
    uint8_t* pkt = stack_buf;
    if (total > sizeof(stack_buf)) {
        heap_buf = (uint8_t*)malloc(total);
        if (!heap_buf) {
            if (close_dest) (void)sys_handle_close(dest_w);
            return -ENOMEM;
        }
        pkt = heap_buf;
    }
    memcpy(pkt, &hdr, sizeof(hdr));
    if (sender_len > 0U) memcpy(pkt + sizeof(hdr), sender_path, sender_len);
    if (len > 0U) memcpy(pkt + sizeof(hdr) + sender_len, buf, len);

    int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    int wr_mode = (flags & MSG_NOSIGNAL) ? 2 : 1;
    silt_sys_lock(&g_unix_connect_lock);
    long w = stream_write_exact(
        dest_w, st_flags, pkt, total, wr_mode, timeo_us_to_ns(snd_us));
    silt_sys_unlock(&g_unix_connect_lock);
    free(heap_buf);
    if (close_dest) (void)sys_handle_close(dest_w);
    if (w < 0) return w;
    return (long)len;
}

static void fill_sockaddr_un(struct sockaddr* addr, socklen_t* addrlen,
                             const char* path, size_t path_len, int is_abstract) {
    if (!addr || !addrlen) return;
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    size_t max_p = sizeof(un.sun_path);
    socklen_t full_len = (socklen_t)sizeof(sa_family_t);
    if (path_len > 0U) {
        if (is_abstract) {
            size_t c = path_len < max_p ? path_len : max_p;
            memcpy(un.sun_path, path, c);
            full_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + c);
        } else {
            size_t c = path_len < (max_p - 1U) ? path_len : (max_p - 1U);
            memcpy(un.sun_path, path, c);
            un.sun_path[c] = '\0';
            full_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + c + 1U);
        }
    }
    socklen_t copy = *addrlen < full_len ? *addrlen : full_len;
    if (copy > 0U) memcpy(addr, &un, copy);
    *addrlen = full_len;
}

static long unix_dgram_recv_packet(SiltSysDesc* d, void* buf, size_t len,
                                   int flags, struct sockaddr* addr,
                                   socklen_t* addrlen, int* truncated_out) {
    if (truncated_out) *truncated_out = 0;
    silt_sys_lock(&g_silt_fd_lock);
    uint32_t rx = d->handle;
    int status_flags = d->status_flags;
    uint64_t rcv_us = d->rcv_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);
    if (!rx) return ((status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT)) ? -EAGAIN : -EINVAL;

    int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    SiltUnixDgramHdr hdr = { 0 };
    long hr = stream_read_exact(rx, st_flags, &hdr, sizeof(hdr), timeo_us_to_ns(rcv_us));
    if (hr <= 0) return hr;
    if ((size_t)hr < sizeof(hdr) || hdr.magic != SILT_UNIX_DGRAM_MAGIC) return -EIO;

    char sender[sizeof(((struct sockaddr_un*)0)->sun_path)];
    size_t slen = hdr.sender_len;
    if (slen > 0U) {
        size_t scopy = slen < sizeof(sender) ? slen : sizeof(sender);
        long sr = stream_read_exact(rx, 0, sender, scopy, 0ULL);
        if (sr < 0) return sr;
        if (slen > scopy) stream_drain_exact(rx, slen - scopy);
        if (addr && addrlen) {
            fill_sockaddr_un(addr, addrlen, sender, scopy, hdr.sender_abstract);
        }
    } else if (addr && addrlen) {
        fill_sockaddr_un(addr, addrlen, NULL, 0, 0);
    }

    size_t plen = hdr.payload_len;
    size_t copy = plen < len ? plen : len;
    if (copy > 0U) {
        long dr = stream_read_exact(rx, 0, buf, copy, 0ULL);
        if (dr < 0) return dr;
    }
    if (plen > copy) {
        stream_drain_exact(rx, plen - copy);
        if (truncated_out) *truncated_out = 1;
    }
    return (flags & MSG_TRUNC) ? (long)plen : (long)copy;
}

long silt_sys_unix_dgram_io(SiltSysDesc* d, void* buf, size_t len, int writing) {
    if (writing) return unix_dgram_send_packet(d, buf, len, 0, NULL, 0);
    return unix_dgram_recv_packet(d, buf, len, 0, NULL, NULL, NULL);
}

int silt_sys_unix_dgram_poll_ready(SiltSysDesc* d, short events,
                                   short* revents_out, int* waitable_out) {
    if (!d || d->kind != SILT_SYS_UNIX_DGRAM) return -EBADF;
    short rev = 0;
    if ((events & POLLIN) && d->handle) {
        int64_t q = (int64_t)sys_rpc(d->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
        if (q < 0) rev |= POLLERR;
        else if (q & NEVA_BYTE_STREAM_READABLE) rev |= POLLIN;
    }
    if (events & POLLOUT) rev |= POLLOUT;
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = (d->handle != 0) ? 1 : 0;
    return 0;
}

typedef struct {
    uint32_t ipv4_host;
    uint8_t  mac[6];
    int      has_mac;
    TcpipAddr6InfoV1 addr6;
    int      has_addr6;
} SiltNetHostIfInfo;

static void net_query_host_if(SiltNetHostIfInfo* info) {
    memset(info, 0, sizeof(*info));
    uint32_t ep = tcpip_endpoint();
    if (!ep) return;
    int64_t ip = (int64_t)sys_ipc_call(ep, TCPIP_GETADDR, 0, 0, 0);
    if (!tcpip_packed_is_error(ip) && ip > 0) {
        info->ipv4_host = (uint32_t)ip;
    }
    int64_t mac = (int64_t)sys_ipc_call(ep, TCPIP_GETMAC, 0, 0, 0);
    if (!tcpip_packed_is_error(mac) && mac != 0) {
        uint64_t m = (uint64_t)mac;
        info->mac[0] = (uint8_t)((m >> 40) & 0xFFU);
        info->mac[1] = (uint8_t)((m >> 32) & 0xFFU);
        info->mac[2] = (uint8_t)((m >> 24) & 0xFFU);
        info->mac[3] = (uint8_t)((m >> 16) & 0xFFU);
        info->mac[4] = (uint8_t)((m >> 8) & 0xFFU);
        info->mac[5] = (uint8_t)(m & 0xFFU);
        info->has_mac = 1;
    }
    TcpipAddr6InfoV1 a6 = { 0 };
    if ((int64_t)sys_ipc_call_buf(ep, TCPIP_GETADDR6, &a6, sizeof(a6), 0, 0) == 0) {
        info->addr6 = a6;
        info->has_addr6 = 1;
    }
}

static size_t nl_align4(size_t n) {
    return (n + 3U) & ~(size_t)3U;
}

static int nl_append_rta(uint8_t* buf, size_t cap, size_t* pos,
                         uint16_t rta_type, const void* data, size_t len) {
    size_t rta_len = sizeof(SiltRtAttr) + len;
    size_t aligned = nl_align4(rta_len);
    if (*pos + aligned > cap) return -1;
    SiltRtAttr rta = { .rta_len = (uint16_t)rta_len, .rta_type = rta_type };
    memset(buf + *pos, 0, aligned);
    memcpy(buf + *pos, &rta, sizeof(rta));
    if (len > 0U) memcpy(buf + *pos + sizeof(rta), data, len);
    *pos += aligned;
    return 0;
}

static void nl_append_link(uint8_t* buf, size_t cap, size_t* pos,
                           uint32_t seq, uint32_t pid,
                           int32_t index, uint16_t arphrd, uint32_t flags,
                           const char* name, const uint8_t* mac, int has_bcast) {
    size_t start = *pos;
    size_t hdr_sz = sizeof(SiltNlMsgHdr) + sizeof(SiltIfInfoMsg);
    if (start + hdr_sz > cap) return;
    memset(buf + start, 0, hdr_sz);
    SiltIfInfoMsg ifi = {
        .ifi_family = AF_UNSPEC,
        .ifi_type = arphrd,
        .ifi_index = index,
        .ifi_flags = flags,
        .ifi_change = 0xFFFFFFFFU,
    };
    memcpy(buf + start + sizeof(SiltNlMsgHdr), &ifi, sizeof(ifi));
    *pos = start + hdr_sz;
    (void)nl_append_rta(buf, cap, pos, SILT_IFLA_IFNAME, name, strlen(name) + 1U);
    if (mac) {
        (void)nl_append_rta(buf, cap, pos, SILT_IFLA_ADDRESS, mac, 6U);
    }
    if (has_bcast) {
        static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        (void)nl_append_rta(buf, cap, pos, SILT_IFLA_BROADCAST, bcast, 6U);
    }
    SiltNlMsgHdr nlh = {
        .nlmsg_len = (uint32_t)(*pos - start),
        .nlmsg_type = SILT_RTM_NEWLINK,
        .nlmsg_flags = SILT_NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    memcpy(buf + start, &nlh, sizeof(nlh));
}

static void nl_append_addr4(uint8_t* buf, size_t cap, size_t* pos,
                            uint32_t seq, uint32_t pid, uint32_t index,
                            uint8_t prefixlen, uint8_t scope,
                            uint32_t ip_host, uint32_t bcast_host,
                            const char* label) {
    size_t start = *pos;
    size_t hdr_sz = sizeof(SiltNlMsgHdr) + sizeof(SiltIfAddrMsg);
    if (start + hdr_sz > cap) return;
    memset(buf + start, 0, hdr_sz);
    SiltIfAddrMsg ifa = {
        .ifa_family = AF_INET,
        .ifa_prefixlen = prefixlen,
        .ifa_flags = SILT_IFA_F_PERMANENT,
        .ifa_scope = scope,
        .ifa_index = index,
    };
    memcpy(buf + start + sizeof(SiltNlMsgHdr), &ifa, sizeof(ifa));
    *pos = start + hdr_sz;
    uint32_t ip_net = htonl(ip_host);
    (void)nl_append_rta(buf, cap, pos, SILT_IFA_ADDRESS, &ip_net, 4U);
    (void)nl_append_rta(buf, cap, pos, SILT_IFA_LOCAL, &ip_net, 4U);
    if (bcast_host != 0U) {
        uint32_t bc_net = htonl(bcast_host);
        (void)nl_append_rta(buf, cap, pos, SILT_IFA_BROADCAST, &bc_net, 4U);
    }
    if (label) {
        (void)nl_append_rta(buf, cap, pos, SILT_IFA_LABEL, label, strlen(label) + 1U);
    }
    SiltNlMsgHdr nlh = {
        .nlmsg_len = (uint32_t)(*pos - start),
        .nlmsg_type = SILT_RTM_NEWADDR,
        .nlmsg_flags = SILT_NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    memcpy(buf + start, &nlh, sizeof(nlh));
}

static void nl_append_addr6(uint8_t* buf, size_t cap, size_t* pos,
                            uint32_t seq, uint32_t pid, uint32_t index,
                            uint8_t prefixlen, uint8_t scope,
                            const uint8_t addr6[16]) {
    size_t start = *pos;
    size_t hdr_sz = sizeof(SiltNlMsgHdr) + sizeof(SiltIfAddrMsg);
    if (start + hdr_sz > cap) return;
    memset(buf + start, 0, hdr_sz);
    SiltIfAddrMsg ifa = {
        .ifa_family = AF_INET6,
        .ifa_prefixlen = prefixlen,
        .ifa_flags = SILT_IFA_F_PERMANENT,
        .ifa_scope = scope,
        .ifa_index = index,
    };
    memcpy(buf + start + sizeof(SiltNlMsgHdr), &ifa, sizeof(ifa));
    *pos = start + hdr_sz;
    (void)nl_append_rta(buf, cap, pos, SILT_IFA_ADDRESS, addr6, 16U);
    SiltNlMsgHdr nlh = {
        .nlmsg_len = (uint32_t)(*pos - start),
        .nlmsg_type = SILT_RTM_NEWADDR,
        .nlmsg_flags = SILT_NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    memcpy(buf + start, &nlh, sizeof(nlh));
}

static void nl_append_done(uint8_t* buf, size_t cap, size_t* pos,
                           uint32_t seq, uint32_t pid) {
    size_t msg_len = sizeof(SiltNlMsgHdr) + sizeof(int32_t);
    if (*pos + msg_len > cap) return;
    SiltNlMsgHdr nlh = {
        .nlmsg_len = (uint32_t)msg_len,
        .nlmsg_type = SILT_NLMSG_DONE,
        .nlmsg_flags = SILT_NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    int32_t zero = 0;
    memcpy(buf + *pos, &nlh, sizeof(nlh));
    memcpy(buf + *pos + sizeof(nlh), &zero, sizeof(zero));
    *pos += msg_len;
}

long silt_sys_netlink_write(SiltSysDesc* d, const void* buf, size_t len) {
    if (!d || d->kind != SILT_SYS_NETLINK) return -EBADF;
    if (!buf && len > 0U) return -EFAULT;
    if (len < sizeof(SiltNlMsgHdr)) return -EINVAL;
    SiltNlMsgHdr req;
    memcpy(&req, buf, sizeof(req));
    uint8_t req_af = AF_UNSPEC;
    if (len >= sizeof(SiltNlMsgHdr) + 1U) {
        req_af = ((const uint8_t*)buf)[sizeof(SiltNlMsgHdr)];
    }

    SiltNetHostIfInfo host;
    net_query_host_if(&host);

    size_t cap = 4096U;
    uint8_t* reply = (uint8_t*)malloc(cap);
    if (!reply) return -ENOMEM;
    size_t pos = 0;
    uint32_t nl_pid = d->handle ? d->handle : (uint32_t)sys_getpid();

    if (req.nlmsg_type == SILT_RTM_GETLINK) {
        static const uint8_t zero_mac[6] = { 0 };
        nl_append_link(
            reply, cap, &pos, req.nlmsg_seq, nl_pid, 1, SILT_ARPHRD_LOOPBACK,
            IFF_UP | IFF_LOOPBACK | IFF_RUNNING, "lo", zero_mac, 0);
        if (host.ipv4_host != 0U || host.has_mac || host.has_addr6) {
            nl_append_link(
                reply, cap, &pos, req.nlmsg_seq, nl_pid, 2, SILT_ARPHRD_ETHER,
                IFF_UP | IFF_BROADCAST | IFF_RUNNING | IFF_MULTICAST,
                "eth0", host.has_mac ? host.mac : zero_mac, 1);
        }
        nl_append_done(reply, cap, &pos, req.nlmsg_seq, nl_pid);
    } else if (req.nlmsg_type == SILT_RTM_GETADDR) {
        if (req_af == AF_UNSPEC || req_af == AF_INET) {
            nl_append_addr4(
                reply, cap, &pos, req.nlmsg_seq, nl_pid, 1U, 8U,
                SILT_RT_SCOPE_HOST, 0x7F000001U, 0U, "lo");
            if (host.ipv4_host != 0U) {
                uint32_t bcast = (host.ipv4_host & 0xFFFFFF00U) | 0xFFU;
                nl_append_addr4(
                    reply, cap, &pos, req.nlmsg_seq, nl_pid, 2U, 24U,
                    SILT_RT_SCOPE_UNIVERSE, host.ipv4_host, bcast, "eth0");
            }
        }
        if (req_af == AF_UNSPEC || req_af == AF_INET6) {
            static const uint8_t lo6[16] = {
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
            };
            nl_append_addr6(
                reply, cap, &pos, req.nlmsg_seq, nl_pid, 1U, 128U,
                SILT_RT_SCOPE_HOST, lo6);
            if (host.has_addr6
                && (host.addr6.flags & TCPIP_ADDR6_FLAG_GLOBAL) != 0U) {
                nl_append_addr6(
                    reply, cap, &pos, req.nlmsg_seq, nl_pid, 2U, 64U,
                    SILT_RT_SCOPE_UNIVERSE, host.addr6.global);
            }
            if (host.has_addr6
                && (host.addr6.flags & TCPIP_ADDR6_FLAG_LINK_LOCAL) != 0U) {
                nl_append_addr6(
                    reply, cap, &pos, req.nlmsg_seq, nl_pid, 2U, 64U,
                    SILT_RT_SCOPE_LINK, host.addr6.link_local);
            }
        }
        nl_append_done(reply, cap, &pos, req.nlmsg_seq, nl_pid);
    } else {
        nl_append_done(reply, cap, &pos, req.nlmsg_seq, nl_pid);
    }

    silt_sys_lock(&g_silt_fd_lock);
    char* old = d->proc_buf;
    d->proc_buf = (char*)reply;
    d->proc_len = pos;
    d->proc_cap = cap;
    d->offset = 0;
    silt_sys_unlock(&g_silt_fd_lock);
    free(old);
    return (long)len;
}

long silt_sys_netlink_read(SiltSysDesc* d, void* buf, size_t len) {
    if (!d || d->kind != SILT_SYS_NETLINK) return -EBADF;
    if (!buf && len > 0U) return -EFAULT;
    silt_sys_lock(&g_silt_fd_lock);
    if (!d->proc_buf || d->offset >= d->proc_len) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -EAGAIN;
    }
    size_t avail = d->proc_len - (size_t)d->offset;
    size_t copy = avail < len ? avail : len;
    if (copy > 0U) memcpy(buf, d->proc_buf + d->offset, copy);
    d->offset += copy;
    if (d->offset >= d->proc_len) {
        d->offset = 0;
        d->proc_len = 0;
    }
    silt_sys_unlock(&g_silt_fd_lock);
    return (long)copy;
}

int silt_sys_netlink_poll_ready(SiltSysDesc* d, short events,
                                short* revents_out, int* waitable_out) {
    if (!d || d->kind != SILT_SYS_NETLINK) return -EBADF;
    short rev = 0;
    silt_sys_lock(&g_silt_fd_lock);
    int readable = (d->proc_buf != NULL && d->offset < d->proc_len);
    silt_sys_unlock(&g_silt_fd_lock);
    if ((events & POLLIN) && readable) rev |= POLLIN;
    if (events & POLLOUT) rev |= POLLOUT;
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = 0;
    return 0;
}

long silt_sys_net_ioctl(SiltSysDesc* d, unsigned long req, long arg) {
    (void)d;
    SiltNetHostIfInfo host;
    if (req == SIOCGIFCONF) {
        struct ifconf* ifc = (struct ifconf*)(uintptr_t)arg;
        if (!ifc) return -EFAULT;
        net_query_host_if(&host);
        int has_eth0 = (host.ipv4_host != 0U);
        int total_ifs = has_eth0 ? 2 : 1;
        int need_bytes = total_ifs * (int)sizeof(struct ifreq);
        if (!ifc->ifc_buf) {
            ifc->ifc_len = need_bytes;
            return 0;
        }
        int max_entries = ifc->ifc_len / (int)sizeof(struct ifreq);
        int count = total_ifs < max_entries ? total_ifs : max_entries;
        for (int i = 0; i < count; i++) {
            struct ifreq* r = &ifc->ifc_req[i];
            memset(r, 0, sizeof(*r));
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof(sin));
            sin.sin_family = AF_INET;
            if (i == 0) {
                strcpy(r->ifr_name, "lo");
                sin.sin_addr.s_addr = htonl(0x7F000001U);
            } else {
                strcpy(r->ifr_name, "eth0");
                sin.sin_addr.s_addr = htonl(host.ipv4_host);
            }
            memcpy(&r->ifr_addr, &sin, sizeof(sin));
        }
        ifc->ifc_len = count * (int)sizeof(struct ifreq);
        return 0;
    }

    struct ifreq* ifr = (struct ifreq*)(uintptr_t)arg;
    switch (req) {
        case SIOCGIFNAME:
            if (!ifr) return -EFAULT;
            net_query_host_if(&host);
            if (ifr->ifr_ifindex == 1) {
                memset(ifr->ifr_name, 0, sizeof(ifr->ifr_name));
                strcpy(ifr->ifr_name, "lo");
                return 0;
            }
            if (ifr->ifr_ifindex == 2
                && (host.ipv4_host != 0U || host.has_mac || host.has_addr6)) {
                memset(ifr->ifr_name, 0, sizeof(ifr->ifr_name));
                strcpy(ifr->ifr_name, "eth0");
                return 0;
            }
            return -ENODEV;
        case SIOCGIFINDEX:
        case SIOCGIFFLAGS:
        case SIOCGIFADDR:
        case SIOCGIFNETMASK:
        case SIOCGIFBRDADDR:
        case SIOCGIFHWADDR:
        case SIOCGIFMTU: {
            if (!ifr) return -EFAULT;
            net_query_host_if(&host);
            int is_lo = (strncmp(ifr->ifr_name, "lo", IFNAMSIZ) == 0);
            int is_eth0 = (strncmp(ifr->ifr_name, "eth0", IFNAMSIZ) == 0)
                && (host.ipv4_host != 0U || host.has_mac || host.has_addr6);
            if (!is_lo && !is_eth0) return -ENODEV;
            if (req == SIOCGIFINDEX) {
                ifr->ifr_ifindex = is_lo ? 1 : 2;
                return 0;
            }
            if (req == SIOCGIFFLAGS) {
                ifr->ifr_flags = (short)(is_lo
                    ? (IFF_UP | IFF_LOOPBACK | IFF_RUNNING)
                    : (IFF_UP | IFF_BROADCAST | IFF_RUNNING | IFF_MULTICAST));
                return 0;
            }
            if (req == SIOCGIFMTU) {
                ifr->ifr_mtu = is_lo ? 65536 : 1500;
                return 0;
            }
            if (req == SIOCGIFHWADDR) {
                memset(&ifr->ifr_hwaddr, 0, sizeof(ifr->ifr_hwaddr));
                ifr->ifr_hwaddr.sa_family = (sa_family_t)(
                    is_lo ? SILT_ARPHRD_LOOPBACK : SILT_ARPHRD_ETHER);
                if (is_eth0 && host.has_mac) {
                    memcpy(ifr->ifr_hwaddr.sa_data, host.mac, 6U);
                }
                return 0;
            }
            if (is_eth0 && host.ipv4_host == 0U) return -EADDRNOTAVAIL;
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof(sin));
            sin.sin_family = AF_INET;
            if (req == SIOCGIFADDR) {
                sin.sin_addr.s_addr = htonl(is_lo ? 0x7F000001U : host.ipv4_host);
                memcpy(&ifr->ifr_addr, &sin, sizeof(sin));
            } else if (req == SIOCGIFNETMASK) {
                sin.sin_addr.s_addr = htonl(is_lo ? 0xFF000000U : 0xFFFFFF00U);
                memcpy(&ifr->ifr_netmask, &sin, sizeof(sin));
            } else if (req == SIOCGIFBRDADDR) {
                sin.sin_addr.s_addr = htonl(is_lo
                    ? 0x7FFFFFFFU : ((host.ipv4_host & 0xFFFFFF00U) | 0xFFU));
                memcpy(&ifr->ifr_broadaddr, &sin, sizeof(sin));
            }
            return 0;
        }
        default:
            return -ENOTTY;
    }
}

long silt_sys_socket(int domain, int type, int protocol) {
    int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    int fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    int nonblock = (type & SOCK_NONBLOCK) ? O_NONBLOCK : 0;

    if (domain == AF_UNIX) {
        if (protocol != 0) return -EPROTONOSUPPORT;
        if (base != SOCK_STREAM && base != SOCK_DGRAM && base != SOCK_SEQPACKET) {
            return -EPROTONOSUPPORT;
        }
        if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
        SiltSysKind k = (base == SOCK_DGRAM)
            ? SILT_SYS_UNIX_DGRAM : SILT_SYS_UNIX_UNBOUND;
        int d = silt_sys_desc_alloc(k, 0, 0, O_RDWR | nonblock, NULL);
        if (d < 0) return d;
        silt_sys_lock(&g_silt_fd_lock);
        g_silt_sys_descs[d].sock_type = (uint8_t)base;
        silt_sys_unlock(&g_silt_fd_lock);
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) { silt_sys_desc_release(d); return fd; }
        return fd;
    }
    if (domain == AF_NETLINK) {
        if (base != SOCK_RAW && base != SOCK_DGRAM) return -EPROTONOSUPPORT;
        if (protocol != SILT_NETLINK_ROUTE) return -EPROTONOSUPPORT;
        if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
        int d = silt_sys_desc_alloc(
            SILT_SYS_NETLINK, (uint32_t)sys_getpid(), 0, O_RDWR | nonblock, NULL);
        if (d < 0) return d;
        silt_sys_lock(&g_silt_fd_lock);
        g_silt_sys_descs[d].sock_type = (uint8_t)base;
        silt_sys_unlock(&g_silt_fd_lock);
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
    silt_sys_lock(&g_silt_fd_lock);
    g_silt_sys_descs[d].sock_type = (uint8_t)base;
    silt_sys_unlock(&g_silt_fd_lock);
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    return fd;
}

long silt_sys_socketpair(int domain, int type, int protocol, int sv[2]) {
    if (!sv) return -EFAULT;
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    if (protocol != 0) return -EPROTONOSUPPORT;
    int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (base != SOCK_STREAM && base != SOCK_DGRAM && base != SOCK_SEQPACKET) {
        return -EPROTONOSUPPORT;
    }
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
    g_silt_sys_descs[da].sock_type = (uint8_t)base;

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
    g_silt_sys_descs[db].sock_type = (uint8_t)base;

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
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t rights = d->rights;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_NETLINK) {
        if (!addr) { silt_sys_fd_release(desc_idx); return -EFAULT; }
        if (addrlen < sizeof(SiltSockaddrNl)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        SiltSockaddrNl nl;
        memcpy(&nl, addr, sizeof(nl));
        if (nl.nl_family != AF_NETLINK) {
            silt_sys_fd_release(desc_idx);
            return -EAFNOSUPPORT;
        }
        silt_sys_lock(&g_silt_fd_lock);
        d->handle = nl.nl_pid ? nl.nl_pid : (uint32_t)sys_getpid();
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return 0;
    }

    if (kind == SILT_SYS_UNIX_UNBOUND || kind == SILT_SYS_UNIX_DGRAM) {
        if (kind == SILT_SYS_UNIX_DGRAM && handle != 0U) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        SiltUnixAddr ua;
        int rc = parse_unix_addr_ex(addr, addrlen, &ua);
        if (rc < 0) { silt_sys_fd_release(desc_idx); return rc; }

        uint32_t rx = 0;
        uint64_t cookie[2] = { 0, 0 };
        rc = unix_rendezvous_bind(&ua, &rx, cookie);
        if (rc < 0) { silt_sys_fd_release(desc_idx); return rc; }

        silt_sys_lock(&g_silt_fd_lock);
        if (d->closing
            || (kind == SILT_SYS_UNIX_UNBOUND && d->kind != SILT_SYS_UNIX_UNBOUND)
            || (kind == SILT_SYS_UNIX_DGRAM && (d->kind != SILT_SYS_UNIX_DGRAM || d->handle != 0U))) {
            silt_sys_unlock(&g_silt_fd_lock);
            uint32_t ep = tcpip_endpoint();
            if (ep) (void)sys_ipc_call(ep, TCPIP_RENDEZVOUS_UNREGISTER, cookie[0], cookie[1], 0);
            (void)sys_handle_close(rx);
            if (!ua.is_abstract) (void)silt_sys_unlinkat(AT_FDCWD, ua.path, 0);
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        if (kind == SILT_SYS_UNIX_UNBOUND) d->kind = SILT_SYS_UNIX_LISTEN;
        d->handle = rx;
        d->rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
        memcpy(d->path, ua.path, ua.path_len);
        d->path[ua.path_len] = '\0';
        d->path_len = (uint16_t)ua.path_len;
        if (ua.is_abstract) d->sock_opts |= SILT_SOCK_OPT_ABSTRACT;
        else d->sock_opts &= (uint8_t)~SILT_SOCK_OPT_ABSTRACT;
        silt_sys_unlock(&g_silt_fd_lock);
        record_bind_cookie(rx, cookie[0], cookie[1]);
        silt_sys_fd_sync_cloexec(desc_idx);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (kind != SILT_SYS_SOCKET) { silt_sys_fd_release(desc_idx); return -ENOTSOCK; }
    if (!addr) { silt_sys_fd_release(desc_idx); return -EFAULT; }
    uint32_t ep = tcpip_endpoint();
    if (!ep) { silt_sys_fd_release(desc_idx); return -EACCES; }
    if ((rights & SILT_SOCK_FLAG_IPV6) != 0) {
        if (addrlen < sizeof(struct sockaddr_in6)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
        if (in6->sin6_family != AF_INET6) {
            silt_sys_fd_release(desc_idx);
            return -EAFNOSUPPORT;
        }
        TcpipAddr6V1 a6 = {
            .port = ntohs(in6->sin6_port),
            .data_len = 0,
            .scope_id = in6->sin6_scope_id,
        };
        memcpy(a6.addr, in6->sin6_addr.s6_addr, sizeof(a6.addr));
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_BIND6, &a6, sizeof(a6), (uint64_t)handle, 0);
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(rc);
    }
    if (addrlen < sizeof(struct sockaddr_in)) {
        silt_sys_fd_release(desc_idx);
        return -EINVAL;
    }
    const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
    if (in->sin_family != AF_INET) {
        silt_sys_fd_release(desc_idx);
        return -EAFNOSUPPORT;
    }
    uint64_t packed = ((uint64_t)ntohl(in->sin_addr.s_addr) << 32)
        | (uint64_t)ntohs(in->sin_port);
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_BIND, (uint64_t)handle, packed, 0);
    silt_sys_fd_release(desc_idx);
    return tcpip_errno(rc);
}

long silt_sys_listen(int fd, int backlog) {
    (void)backlog;
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    silt_sys_unlock(&g_silt_fd_lock);
    if (kind == SILT_SYS_UNIX_LISTEN) {
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (kind == SILT_SYS_UNIX_DGRAM || kind == SILT_SYS_NETLINK) {
        silt_sys_fd_release(desc_idx);
        return -EOPNOTSUPP;
    }
    if (kind != SILT_SYS_SOCKET) {
        silt_sys_fd_release(desc_idx);
        return -ENOTSOCK;
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_LISTEN, (uint64_t)handle, 0, 0);
    silt_sys_fd_release(desc_idx);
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
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (silt_sys_fd_capacity(1) < 0) {
        silt_sys_fd_release(desc_idx);
        return -EMFILE;
    }

    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t rights = d->rights;
    uint8_t sock_type = d->sock_type;
    int status_flags = d->status_flags;
    uint64_t rcv_timeo_us = d->rcv_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    uint64_t deadline = timeo_compute_deadline(timeo_us_to_ns(rcv_timeo_us));

    if (kind == SILT_SYS_UNIX_LISTEN) {
        uint64_t epoch = sys_signal_epoch();
        for (;;) {
            uint8_t marker = 0;
            int64_t got = (int64_t)sys_rpc(
                handle, BYTE_STREAM_RPC_READ,
                (uint64_t)(uintptr_t)&marker, 1);
            if (got == NEVA_STATUS_WOULD_BLOCK) {
                if (status_flags & O_NONBLOCK) {
                    silt_sys_fd_release(desc_idx);
                    return -EAGAIN;
                }
                if (deadline != NEVA_DEADLINE_INFINITE
                    && silt_sys_now_ns() >= deadline) {
                    silt_sys_fd_release(desc_idx);
                    return -EAGAIN;
                }
                int64_t ev = (int64_t)sys_rpc(
                    handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
                if (ev <= 0 || ev > UINT32_MAX) { sys_sleep(1); continue; }
                // Re-check after arming the one-shot change event to avoid lost wakeups.
                got = (int64_t)sys_rpc(
                    handle, BYTE_STREAM_RPC_READ,
                    (uint64_t)(uintptr_t)&marker, 1);
                if (got == NEVA_STATUS_WOULD_BLOCK) {
                    NevaStatus st = sys_event_wait_epoch(
                        (uint32_t)ev, deadline, epoch);
                    (void)sys_handle_close((uint32_t)ev);
                    if (st == NEVA_STATUS_INTERRUPTED) {
                        silt_sys_fd_release(desc_idx);
                        return -EINTR;
                    }
                    if (st == NEVA_STATUS_TIMED_OUT) {
                        silt_sys_fd_release(desc_idx);
                        return -EAGAIN;
                    }
                    continue;
                }
                (void)sys_handle_close((uint32_t)ev);
            }
            if (got == 1) {
                uint32_t c2s_r = 0, s2c_w = 0;
                if (unix_accept_recv_pair(handle, &c2s_r, &s2c_w) < 0) {
                    silt_sys_fd_release(desc_idx);
                    return -ECONNABORTED;
                }
                int nd = silt_sys_desc_alloc(
                    SILT_SYS_SOCKETPAIR, c2s_r,
                    HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
                    O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), NULL);
                if (nd < 0) {
                    (void)sys_handle_close(c2s_r);
                    (void)sys_handle_close(s2c_w);
                    silt_sys_fd_release(desc_idx);
                    return nd;
                }
                silt_sys_lock(&g_silt_fd_lock);
                g_silt_sys_descs[nd].aux_handle = s2c_w;
                g_silt_sys_descs[nd].sock_type = sock_type ? sock_type : SOCK_STREAM;
                silt_sys_unlock(&g_silt_fd_lock);
                int nfd = silt_sys_fd_alloc_from(
                    nd, 0, (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
                if (nfd < 0) {
                    silt_sys_desc_release(nd);
                    silt_sys_fd_release(desc_idx);
                    return nfd;
                }
                silt_sys_fd_sync_cloexec(nd);
                if (addr && addrlen) {
                    struct sockaddr_un un = { .sun_family = AF_UNIX };
                    socklen_t copy = *addrlen < sizeof(sa_family_t)
                        ? *addrlen : (socklen_t)sizeof(sa_family_t);
                    if (copy > 0) memcpy(addr, &un, copy);
                    *addrlen = sizeof(sa_family_t);
                }
                silt_sys_fd_release(desc_idx);
                return nfd;
            }
            silt_sys_fd_release(desc_idx);
            return -ECONNABORTED;
        }
    }

    if (kind != SILT_SYS_SOCKET) {
        silt_sys_fd_release(desc_idx);
        return -ENOTSOCK;
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    int is_v6 = (rights & SILT_SOCK_FLAG_IPV6) != 0;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        TcpipAddr6V1 peer6 = { 0 };
        int64_t rc = is_v6
            ? (int64_t)sys_ipc_call_buf(
                ep, TCPIP_ACCEPT6, &peer6, sizeof(peer6), (uint64_t)handle, 0)
            : (int64_t)sys_ipc_call(
                ep, TCPIP_ACCEPT, (uint64_t)handle, 0, 0);
        if (rc >= 0) {
            int nd = silt_sys_desc_alloc(
                SILT_SYS_SOCKET, (uint32_t)rc,
                is_v6 ? SILT_SOCK_FLAG_IPV6 : 0U,
                O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0), NULL);
            if (nd < 0) {
                silt_sys_socket_close_id((int)rc);
                silt_sys_fd_release(desc_idx);
                return nd;
            }
            int nfd = silt_sys_fd_alloc_from(nd, 0, (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
            if (nfd < 0) {
                silt_sys_desc_release(nd);
                silt_sys_fd_release(desc_idx);
                return nfd;
            }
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
            silt_sys_fd_release(desc_idx);
            return nfd;
        }
        if (rc == NEVA_STATUS_WOULD_BLOCK && (status_flags & O_NONBLOCK) == 0) {
            if (deadline != NEVA_DEADLINE_INFINITE
                && silt_sys_now_ns() >= deadline) {
                silt_sys_fd_release(desc_idx);
                return -EAGAIN;
            }
            if (tcpip_wait_event(
                    timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
                silt_sys_fd_release(desc_idx);
                return -EINTR;
            }
            continue;
        }
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(rc);
    }
}

long silt_sys_connect(int fd, const struct sockaddr* addr, socklen_t addrlen) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t rights = d->rights;
    int status_flags = d->status_flags;
    uint64_t snd_timeo_us = d->snd_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_UNIX_DGRAM) {
        if (!addr) { silt_sys_fd_release(desc_idx); return -EFAULT; }
        if (addrlen >= sizeof(sa_family_t) && addr->sa_family == AF_UNSPEC) {
            silt_sys_lock(&g_silt_fd_lock);
            uint32_t old_w = d->aux_handle;
            d->aux_handle = 0;
            silt_sys_unlock(&g_silt_fd_lock);
            if (old_w) (void)sys_handle_close(old_w);
            silt_sys_fd_release(desc_idx);
            return 0;
        }
        SiltUnixAddr ua;
        int rc = parse_unix_addr_ex(addr, addrlen, &ua);
        if (rc < 0) { silt_sys_fd_release(desc_idx); return rc; }
        uint32_t dest_w = 0;
        rc = unix_rendezvous_lookup(&ua, &dest_w);
        if (rc < 0) { silt_sys_fd_release(desc_idx); return rc; }
        silt_sys_lock(&g_silt_fd_lock);
        uint32_t old_w = d->aux_handle;
        d->aux_handle = dest_w;
        silt_sys_unlock(&g_silt_fd_lock);
        if (old_w) (void)sys_handle_close(old_w);
        silt_sys_fd_sync_cloexec(desc_idx);
        silt_sys_fd_release(desc_idx);
        return 0;
    }

    if (kind == SILT_SYS_UNIX_UNBOUND) {
        SiltUnixAddr ua;
        int rc = parse_unix_addr_ex(addr, addrlen, &ua);
        if (rc < 0) { silt_sys_fd_release(desc_idx); return rc; }
        uint32_t listen_w = NEVA_INVALID_HANDLE;
        rc = unix_rendezvous_lookup(&ua, &listen_w);
        if (rc < 0) { silt_sys_fd_release(desc_idx); return rc; }

        uint32_t c2s_r = 0, c2s_w = 0, s2c_r = 0, s2c_w = 0;
        if (sys_byte_stream_create(&c2s_r, &c2s_w) != NEVA_STATUS_OK
            || sys_byte_stream_create(&s2c_r, &s2c_w) != NEVA_STATUS_OK) {
            if (c2s_r) (void)sys_handle_close(c2s_r);
            if (c2s_w) (void)sys_handle_close(c2s_w);
            (void)sys_handle_close(listen_w);
            silt_sys_fd_release(desc_idx);
            return -ENOMEM;
        }
        uint64_t conn_id = unix_next_conn_id();
        uint64_t tag_c2s = SILT_UNIX_TAG_VALID | conn_id;
        uint64_t tag_s2c = SILT_UNIX_TAG_VALID | SILT_UNIX_TAG_S2C | conn_id;

        // Serialize intra-process connects and tag both halves with a unique
        // 62-bit conn_id so concurrent clients across threads or processes
        // can never cross-wire their ByteStream pairs in accept().
        silt_sys_lock(&g_unix_connect_lock);
        int64_t h1 = unix_send_handle_retry(listen_w, c2s_r, tag_c2s);
        int64_t h2 = (h1 == NEVA_STATUS_OK)
            ? unix_send_handle_retry(listen_w, s2c_w, tag_s2c) : -1;
        int64_t b1 = (h2 == NEVA_STATUS_OK)
            ? unix_write_marker_retry(listen_w) : -1;
        silt_sys_unlock(&g_unix_connect_lock);

        (void)sys_handle_close(c2s_r);
        (void)sys_handle_close(s2c_w);
        (void)sys_handle_close(listen_w);
        if (b1 != 1) {
            (void)sys_handle_close(s2c_r);
            (void)sys_handle_close(c2s_w);
            silt_sys_fd_release(desc_idx);
            return -ECONNREFUSED;
        }
        silt_sys_lock(&g_silt_fd_lock);
        if (d->kind != SILT_SYS_UNIX_UNBOUND || d->closing) {
            silt_sys_unlock(&g_silt_fd_lock);
            (void)sys_handle_close(s2c_r);
            (void)sys_handle_close(c2s_w);
            silt_sys_fd_release(desc_idx);
            return -EISCONN;
        }
        d->kind = SILT_SYS_SOCKETPAIR;
        d->handle = s2c_r;
        d->aux_handle = c2s_w;
        d->rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER;
        memcpy(d->path, ua.path, ua.path_len);
        d->path[ua.path_len] = '\0';
        d->path_len = (uint16_t)ua.path_len;
        if (ua.is_abstract) d->sock_opts |= SILT_SOCK_OPT_ABSTRACT;
        else d->sock_opts &= (uint8_t)~SILT_SOCK_OPT_ABSTRACT;
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_sync_cloexec(desc_idx);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (kind != SILT_SYS_SOCKET) {
        silt_sys_fd_release(desc_idx);
        return -ENOTSOCK;
    }
    if (!addr) {
        silt_sys_fd_release(desc_idx);
        return -EFAULT;
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    int64_t rc;
    if ((rights & SILT_SOCK_FLAG_IPV6) != 0) {
        if (addrlen < sizeof(struct sockaddr_in6)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
        if (in6->sin6_family != AF_INET6) {
            silt_sys_fd_release(desc_idx);
            return -EAFNOSUPPORT;
        }
        TcpipAddr6V1 a6 = {
            .port = ntohs(in6->sin6_port),
            .data_len = 0,
            .scope_id = in6->sin6_scope_id,
        };
        memcpy(a6.addr, in6->sin6_addr.s6_addr, sizeof(a6.addr));
        rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_CONNECT6, &a6, sizeof(a6), (uint64_t)handle, 0);
    } else {
        if (addrlen < sizeof(struct sockaddr_in)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
        if (in->sin_family != AF_INET) {
            silt_sys_fd_release(desc_idx);
            return -EAFNOSUPPORT;
        }
        uint64_t packed = ((uint64_t)ntohl(in->sin_addr.s_addr) << 32)
            | (uint64_t)ntohs(in->sin_port);
        rc = (int64_t)sys_ipc_call(
            ep, TCPIP_CONNECT, (uint64_t)handle, packed, 0);
    }
    if (rc < 0) {
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(rc);
    }

    int64_t state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)handle, 0, 0);
    if (tcpip_packed_is_error(state)) {
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(state);
    }
    int tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
    if (tcp_state == 0) {
        int64_t stype = (int64_t)sys_ipc_call(
            ep, TCPIP_GETTYPE, (uint64_t)handle, 0, 0);
        if (stype == SOCK_DGRAM) {
            silt_sys_fd_release(desc_idx);
            return 0;
        }
    }

    if (status_flags & O_NONBLOCK) {
        silt_sys_fd_release(desc_idx);
        return tcp_state == TCPIP_TCP_ESTABLISHED ? 0 : -EINPROGRESS;
    }

    int has_snd_timeo = (snd_timeo_us > 0ULL);
    uint64_t deadline = has_snd_timeo
        ? timeo_compute_deadline(timeo_us_to_ns(snd_timeo_us))
        : (silt_sys_now_ns() + 10000000000ULL);
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        state = (int64_t)sys_ipc_call(ep, TCPIP_GETSTATE, (uint64_t)handle, 0, 0);
        if (tcpip_packed_is_error(state)) {
            silt_sys_fd_release(desc_idx);
            return tcpip_errno(state);
        }
        tcp_state = (int)((uint64_t)state & 0xFFFFFFFFU);
        int32_t err = (int32_t)((uint64_t)state >> 32);
        if (tcp_state == TCPIP_TCP_ESTABLISHED || tcp_state == TCPIP_TCP_CLOSE_WAIT) {
            silt_sys_fd_release(desc_idx);
            return 0;
        }
        if (tcp_state == TCPIP_TCP_CLOSED) {
            silt_sys_fd_release(desc_idx);
            return err ? tcpip_errno(err) : -ECONNREFUSED;
        }
        uint64_t now = silt_sys_now_ns();
        if (deadline != NEVA_DEADLINE_INFINITE && now >= deadline) {
            silt_sys_fd_release(desc_idx);
            return has_snd_timeo ? -EINPROGRESS : -ETIMEDOUT;
        }
        uint64_t step = timeo_step_deadline(deadline, 50000000ULL);
        if (tcpip_wait_event(step, epoch) < 0) {
            silt_sys_fd_release(desc_idx);
            return -EINTR;
        }
    }
}

static long sock_name_query(int fd, struct sockaddr* addr, socklen_t* addrlen,
                            uint32_t method) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (!addr || !addrlen) {
        silt_sys_fd_release(desc_idx);
        return -EFAULT;
    }
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t rights = d->rights;
    uint16_t path_len = d->path_len;
    uint8_t sock_opts = d->sock_opts;
    char saved_path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    size_t sp_len = 0;
    if (path_len > 0U) {
        sp_len = path_len < sizeof(saved_path) ? path_len : sizeof(saved_path);
        memcpy(saved_path, d->path, sp_len);
    } else if (d->path[0] != '\0') {
        sp_len = strnlen(d->path, sizeof(saved_path) - 1U);
        memcpy(saved_path, d->path, sp_len);
    }
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_NETLINK) {
        SiltSockaddrNl nl = {
            .nl_family = AF_NETLINK,
            .nl_pad = 0,
            .nl_pid = (method == TCPIP_GETPEERNAME) ? 0U : handle,
            .nl_groups = 0,
        };
        socklen_t copy = *addrlen < sizeof(nl) ? *addrlen : (socklen_t)sizeof(nl);
        if (copy > 0U) memcpy(addr, &nl, copy);
        *addrlen = sizeof(nl);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (kind == SILT_SYS_UNIX_UNBOUND || kind == SILT_SYS_UNIX_LISTEN
        || kind == SILT_SYS_SOCKETPAIR || kind == SILT_SYS_UNIX_DGRAM) {
        int show_name = (method == TCPIP_GETSOCKNAME && (kind == SILT_SYS_UNIX_LISTEN
                            || kind == SILT_SYS_UNIX_DGRAM))
            || (method == TCPIP_GETPEERNAME && kind == SILT_SYS_SOCKETPAIR);
        if (show_name && sp_len > 0U) {
            fill_sockaddr_un(
                addr, addrlen, saved_path, sp_len,
                (sock_opts & SILT_SOCK_OPT_ABSTRACT) != 0);
        } else {
            fill_sockaddr_un(addr, addrlen, NULL, 0, 0);
        }
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (kind != SILT_SYS_SOCKET) {
        silt_sys_fd_release(desc_idx);
        return -ENOTSOCK;
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    if ((rights & SILT_SOCK_FLAG_IPV6) != 0) {
        uint32_t method6 = (method == TCPIP_GETPEERNAME)
            ? TCPIP_GETPEERNAME6 : TCPIP_GETSOCKNAME6;
        TcpipAddr6V1 a6 = { 0 };
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, method6, &a6, sizeof(a6), (uint64_t)handle, 0);
        silt_sys_fd_release(desc_idx);
        if (rc < 0) return tcpip_errno(rc);
        fill_sockaddr_in6(addr, addrlen, &a6);
        return 0;
    }
    int64_t rc = (int64_t)sys_ipc_call(ep, method, (uint64_t)handle, 0, 0);
    silt_sys_fd_release(desc_idx);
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
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t rights = d->rights;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind != SILT_SYS_SOCKET && kind != SILT_SYS_SOCKETPAIR
        && kind != SILT_SYS_UNIX_UNBOUND && kind != SILT_SYS_UNIX_LISTEN
        && kind != SILT_SYS_UNIX_DGRAM && kind != SILT_SYS_NETLINK) {
        silt_sys_fd_release(desc_idx);
        return -ENOTSOCK;
    }
    if (level == SOL_SOCKET
        && (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO)) {
        if (!optval) {
            silt_sys_fd_release(desc_idx);
            return -EFAULT;
        }
        if (optlen < (socklen_t)sizeof(struct timeval)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        struct timeval tv;
        memcpy(&tv, optval, sizeof(tv));
        if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) {
            silt_sys_fd_release(desc_idx);
            return -EDOM;
        }
        uint64_t us = 0ULL;
        if (tv.tv_sec > 0 || tv.tv_usec > 0) {
            uint64_t sec = (uint64_t)tv.tv_sec;
            uint64_t usec = (uint64_t)tv.tv_usec;
            us = (sec > (UINT64_MAX - usec) / 1000000ULL)
                ? UINT64_MAX : (sec * 1000000ULL + usec);
        }
        silt_sys_lock(&g_silt_fd_lock);
        if (optname == SO_RCVTIMEO) d->rcv_timeo_us = us;
        else d->snd_timeo_us = us;
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (level == IPPROTO_TCP
        && (optname == TCP_FASTOPEN || optname == TCP_FASTOPEN_CONNECT)) {
        silt_sys_fd_release(desc_idx);
        return -ENOPROTOOPT;
    }
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if (kind != SILT_SYS_SOCKET
            || (rights & SILT_SOCK_FLAG_IPV6) == 0) {
            silt_sys_fd_release(desc_idx);
            return -ENOPROTOOPT;
        }
        if (!optval || optlen < sizeof(int)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        uint32_t ep = tcpip_endpoint();
        if (!ep) {
            silt_sys_fd_release(desc_idx);
            return -EACCES;
        }
        int val = 0;
        memcpy(&val, optval, sizeof(val));
        uint64_t packed = ((uint64_t)TCPIP_OPT_IPV6_V6ONLY << 32)
            | (val ? 1ULL : 0ULL);
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_SETOPT, (uint64_t)handle, packed, 0);
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(rc);
    }
    if (optval && optlen >= sizeof(int)) {
        int val = 0;
        memcpy(&val, optval, sizeof(val));
        if (level == SOL_SOCKET && optname == SO_REUSEADDR) {
            silt_sys_lock(&g_silt_fd_lock);
            if (val) d->sock_opts |= SILT_SOCK_OPT_REUSEADDR;
            else d->sock_opts &= (uint8_t)~SILT_SOCK_OPT_REUSEADDR;
            silt_sys_unlock(&g_silt_fd_lock);
        } else if (level == SOL_SOCKET && optname == SO_REUSEPORT) {
            silt_sys_lock(&g_silt_fd_lock);
            if (val) d->sock_opts |= SILT_SOCK_OPT_REUSEPORT;
            else d->sock_opts &= (uint8_t)~SILT_SOCK_OPT_REUSEPORT;
            silt_sys_unlock(&g_silt_fd_lock);
        } else if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
            silt_sys_lock(&g_silt_fd_lock);
            if (val) d->sock_opts |= SILT_SOCK_OPT_NODELAY;
            else d->sock_opts &= (uint8_t)~SILT_SOCK_OPT_NODELAY;
            silt_sys_unlock(&g_silt_fd_lock);
        }
        if (kind == SILT_SYS_SOCKET) {
            uint32_t ep = tcpip_endpoint();
            if (ep && level == SOL_SOCKET
                && (optname == SO_REUSEADDR || optname == SO_REUSEPORT)) {
                uint64_t packed = ((uint64_t)TCPIP_OPT_REUSEADDR << 32)
                    | (val ? 1ULL : 0ULL);
                (void)sys_ipc_call(ep, TCPIP_SETOPT, handle, packed, 0);
            } else if (ep && level == IPPROTO_TCP && optname == TCP_NODELAY) {
                uint64_t packed = ((uint64_t)TCPIP_OPT_NODELAY << 32)
                    | (val ? 1ULL : 0ULL);
                (void)sys_ipc_call(ep, TCPIP_SETOPT, handle, packed, 0);
            }
        }
    }
    silt_sys_fd_release(desc_idx);
    return 0;
}

long silt_sys_getsockopt(int fd, int level, int optname, void* optval,
                         socklen_t* optlen) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t aux_handle = d->aux_handle;
    uint32_t rights = d->rights;
    uint8_t sock_type = d->sock_type;
    uint8_t sock_opts = d->sock_opts;
    uint64_t rcv_timeo_us = d->rcv_timeo_us;
    uint64_t snd_timeo_us = d->snd_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if (level == SOL_SOCKET
        && (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO)) {
        if (kind != SILT_SYS_SOCKET && kind != SILT_SYS_SOCKETPAIR
            && kind != SILT_SYS_UNIX_UNBOUND && kind != SILT_SYS_UNIX_LISTEN
            && kind != SILT_SYS_UNIX_DGRAM && kind != SILT_SYS_NETLINK) {
            silt_sys_fd_release(desc_idx);
            return -ENOTSOCK;
        }
        if (!optval || !optlen) {
            silt_sys_fd_release(desc_idx);
            return -EFAULT;
        }
        if (*optlen < (socklen_t)sizeof(struct timeval)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        uint64_t us = (optname == SO_RCVTIMEO) ? rcv_timeo_us : snd_timeo_us;
        struct timeval tv;
        tv.tv_sec = (time_t)(us / 1000000ULL);
        tv.tv_usec = (suseconds_t)(us % 1000000ULL);
        memcpy(optval, &tv, sizeof(tv));
        *optlen = (socklen_t)sizeof(tv);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (level == SOL_SOCKET && optname == SO_PEERCRED) {
        if (kind != SILT_SYS_SOCKET && kind != SILT_SYS_SOCKETPAIR
            && kind != SILT_SYS_UNIX_UNBOUND && kind != SILT_SYS_UNIX_LISTEN
            && kind != SILT_SYS_UNIX_DGRAM && kind != SILT_SYS_NETLINK) {
            silt_sys_fd_release(desc_idx);
            return -ENOTSOCK;
        }
        if (kind != SILT_SYS_SOCKETPAIR) {
            silt_sys_fd_release(desc_idx);
            return -ENOTSUP;
        }
        if (!optval || !optlen || *optlen < sizeof(struct ucred)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        uint32_t stream_h = handle ? handle : aux_handle;
        if (!stream_h) {
            silt_sys_fd_release(desc_idx);
            return -ENOTCONN;
        }
        NevaByteStreamPeerCredV1 peer = { 0 };
        int64_t rc = (int64_t)sys_rpc(
            stream_h, BYTE_STREAM_RPC_PEER_CRED,
            (uint64_t)(uintptr_t)&peer, sizeof(peer));
        silt_sys_fd_release(desc_idx);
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
    if (level == SOL_SOCKET && optname == SO_ERROR && kind == SILT_SYS_SOCKET) {
        if (!optval || !optlen || *optlen < sizeof(int)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        int err_val = 0;
        uint32_t ep = tcpip_endpoint();
        if (ep) {
            int64_t st = (int64_t)sys_ipc_call(
                ep, TCPIP_GETSTATE, (uint64_t)handle,
                TCPIP_GETSTATE_FLAG_CLEAR_ERROR, 0);
            if (tcpip_packed_is_error(st)) {
                err_val = -tcpip_errno(st);
            } else {
                int32_t raw_err = (int32_t)((uint64_t)st >> 32);
                if (raw_err < 0) err_val = -tcpip_errno(raw_err);
            }
        }
        silt_sys_fd_release(desc_idx);
        memcpy(optval, &err_val, sizeof(err_val));
        *optlen = sizeof(err_val);
        return 0;
    }
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if (kind != SILT_SYS_SOCKET
            || (rights & SILT_SOCK_FLAG_IPV6) == 0) {
            silt_sys_fd_release(desc_idx);
            return -ENOPROTOOPT;
        }
        if (!optval || !optlen || *optlen < sizeof(int)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        uint32_t ep = tcpip_endpoint();
        if (!ep) {
            silt_sys_fd_release(desc_idx);
            return -EACCES;
        }
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_GETOPT, (uint64_t)handle, TCPIP_OPT_IPV6_V6ONLY, 0);
        silt_sys_fd_release(desc_idx);
        if (rc < 0) return tcpip_errno(rc);
        int val = rc ? 1 : 0;
        memcpy(optval, &val, sizeof(val));
        *optlen = sizeof(val);
        return 0;
    }
    if (level == IPPROTO_IP && optname == IP_OPTIONS) {
        silt_sys_fd_release(desc_idx);
        if (!optlen) return -EFAULT;
        *optlen = 0;
        return 0;
    }
    if (level == SOL_SOCKET || level == IPPROTO_TCP) {
        if (optval && optlen && *optlen >= sizeof(int)) {
            int val = 0;
            if (level == SOL_SOCKET) {
                if (kind == SILT_SYS_SOCKET && optname == SO_TYPE) {
                    uint32_t ep = tcpip_endpoint();
                    int64_t stype = ep ? (int64_t)sys_ipc_call(
                        ep, TCPIP_GETTYPE, (uint64_t)handle, 0, 0) : -1;
                    val = (stype == SOCK_DGRAM) ? SOCK_DGRAM : SOCK_STREAM;
                } else if (kind == SILT_SYS_SOCKET && optname == SO_ACCEPTCONN) {
                    uint32_t ep = tcpip_endpoint();
                    int64_t st = ep ? (int64_t)sys_ipc_call(
                        ep, TCPIP_GETSTATE, (uint64_t)handle, 0, 0) : -1;
                    val = (!tcpip_packed_is_error(st)
                           && ((uint64_t)st & 0xFFFFFFFFU) == TCPIP_TCP_LISTEN)
                        ? 1 : 0;
                } else if (optname == SO_TYPE) {
                    val = sock_type ? (int)sock_type : SOCK_STREAM;
                } else if (optname == SO_REUSEADDR) {
                    if (kind == SILT_SYS_SOCKET) {
                        uint32_t ep = tcpip_endpoint();
                        int64_t rc = ep ? (int64_t)sys_ipc_call(
                            ep, TCPIP_GETOPT, (uint64_t)handle,
                            TCPIP_OPT_REUSEADDR, 0) : -1;
                        val = (rc >= 0) ? (rc ? 1 : 0)
                            : ((sock_opts & SILT_SOCK_OPT_REUSEADDR) ? 1 : 0);
                    } else {
                        val = (sock_opts & SILT_SOCK_OPT_REUSEADDR) ? 1 : 0;
                    }
                } else if (optname == SO_REUSEPORT) {
                    val = (sock_opts & SILT_SOCK_OPT_REUSEPORT) ? 1 : 0;
                } else if (optname == SO_SNDBUF || optname == SO_RCVBUF) {
                    val = (int)NEVA_BYTE_STREAM_CAPACITY;
                } else if (optname == SO_DOMAIN) {
                    if (kind == SILT_SYS_SOCKET) {
                        val = (rights & SILT_SOCK_FLAG_IPV6)
                            ? AF_INET6 : AF_INET;
                    } else if (kind == SILT_SYS_NETLINK) {
                        val = AF_NETLINK;
                    } else {
                        val = AF_UNIX;
                    }
                } else if (optname == SO_ACCEPTCONN) {
                    val = (kind == SILT_SYS_UNIX_LISTEN) ? 1 : 0;
                }
            } else if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
                if (kind == SILT_SYS_SOCKET) {
                    uint32_t ep = tcpip_endpoint();
                    int64_t rc = ep ? (int64_t)sys_ipc_call(
                        ep, TCPIP_GETOPT, (uint64_t)handle,
                        TCPIP_OPT_NODELAY, 0) : -1;
                    val = (rc >= 0) ? (rc ? 1 : 0)
                        : ((sock_opts & SILT_SOCK_OPT_NODELAY) ? 1 : 0);
                } else {
                    val = (sock_opts & SILT_SOCK_OPT_NODELAY) ? 1 : 0;
                }
            }
            memcpy(optval, &val, sizeof(int));
            *optlen = sizeof(int);
        }
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    silt_sys_fd_release(desc_idx);
    return -ENOPROTOOPT;
}

long silt_sys_sendto(int fd, const void* buf, size_t len, int flags,
                     const struct sockaddr* addr, socklen_t addrlen) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (!buf && len > 0) {
        silt_sys_fd_release(desc_idx);
        return -EFAULT;
    }
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t aux_handle = d->aux_handle;
    uint32_t rights = d->rights;
    uint8_t sock_type = d->sock_type;
    int status_flags = d->status_flags;
    uint64_t snd_timeo_us = d->snd_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_UNIX_DGRAM) {
        long rc = unix_dgram_send_packet(d, buf, len, flags, addr, addrlen);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind == SILT_SYS_NETLINK) {
        long rc = silt_sys_netlink_write(d, buf, len);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind != SILT_SYS_SOCKET) {
        if (addr) {
            silt_sys_fd_release(desc_idx);
            return -EISCONN;
        }
        if (kind == SILT_SYS_SOCKETPAIR) {
            int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
            int wr_mode = (flags & MSG_NOSIGNAL) ? 2 : 1;
            long rc = (sock_type != 0 && sock_type != SOCK_STREAM)
                ? unix_framed_send(aux_handle, st_flags, buf, len, wr_mode,
                                   timeo_us_to_ns(snd_timeo_us))
                : silt_sys_stream_io_timeout(
                    aux_handle, st_flags, (void*)(uintptr_t)buf, len, wr_mode,
                    timeo_us_to_ns(snd_timeo_us));
            silt_sys_fd_release(desc_idx);
            return rc;
        }
        silt_sys_fd_release(desc_idx);
        return silt_sys_write(fd, buf, len);
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    int sock_id = (int)handle;

    if (addr) {
        if ((rights & SILT_SOCK_FLAG_IPV6) != 0) {
            if (addrlen < sizeof(struct sockaddr_in6)) {
                silt_sys_fd_release(desc_idx);
                return -EINVAL;
            }
            const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
            if (in6->sin6_family != AF_INET6) {
                silt_sys_fd_release(desc_idx);
                return -EAFNOSUPPORT;
            }
            if (len > TCPIP_IPC_CHUNK) {
                silt_sys_fd_release(desc_idx);
                return -EMSGSIZE;
            }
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
            silt_sys_fd_release(desc_idx);
            if (rc < 0) return tcpip_errno(rc);
            return (long)rc;
        }
        if (addrlen < sizeof(struct sockaddr_in)) {
            silt_sys_fd_release(desc_idx);
            return -EINVAL;
        }
        const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
        if (sin->sin_family != AF_INET) {
            silt_sys_fd_release(desc_idx);
            return -EAFNOSUPPORT;
        }
        if (len > TCPIP_IPC_CHUNK) {
            silt_sys_fd_release(desc_idx);
            return -EMSGSIZE;
        }
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        uint16_t port = ntohs(sin->sin_port);
        uint64_t packed = ((uint64_t)ip << 32)
                        | ((uint64_t)((uint32_t)sock_id & 0xFFFFU) << 16)
                        | (uint64_t)port;
        int64_t rc = (int64_t)sys_ipc_call_buf(
            ep, TCPIP_SENDTO, len > 0 ? buf : "", (uint32_t)len, packed, 0);
        silt_sys_fd_release(desc_idx);
        if (rc < 0) return tcpip_errno(rc);
        return (long)rc;
    }

    int nonblock = (status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t deadline = timeo_compute_deadline(timeo_us_to_ns(snd_timeo_us));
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
            if (nonblock) {
                silt_sys_fd_release(desc_idx);
                return -EAGAIN;
            }
            if (deadline != NEVA_DEADLINE_INFINITE
                && silt_sys_now_ns() >= deadline) {
                silt_sys_fd_release(desc_idx);
                return -EAGAIN;
            }
            if (tcpip_wait_event(
                    timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
                silt_sys_fd_release(desc_idx);
                return -EINTR;
            }
            continue;
        }
        if (sent > 0) break;
        if (rc == NEVA_STATUS_PEER_CLOSED && !(flags & MSG_NOSIGNAL)) {
            silt_sys_fd_release(desc_idx);
            (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
            return -EPIPE;
        }
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(rc);
    }
    silt_sys_fd_release(desc_idx);
    return (long)sent;
}

long silt_sys_recvfrom(int fd, void* buf, size_t len, int flags,
                       struct sockaddr* addr, socklen_t* addrlen) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (!buf && len > 0) {
        silt_sys_fd_release(desc_idx);
        return -EFAULT;
    }
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t rights = d->rights;
    uint8_t sock_type = d->sock_type;
    int status_flags = d->status_flags;
    uint64_t rcv_timeo_us = d->rcv_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_UNIX_DGRAM) {
        long rc = unix_dgram_recv_packet(d, buf, len, flags, addr, addrlen, NULL);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind == SILT_SYS_NETLINK) {
        long rc = silt_sys_netlink_read(d, buf, len);
        if (rc >= 0 && addr && addrlen) {
            SiltSockaddrNl nl = { .nl_family = AF_NETLINK };
            socklen_t copy = *addrlen < sizeof(nl) ? *addrlen : (socklen_t)sizeof(nl);
            if (copy > 0U) memcpy(addr, &nl, copy);
            *addrlen = sizeof(nl);
        }
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind != SILT_SYS_SOCKET) {
        if (addr && addrlen) *addrlen = 0;
        if (kind == SILT_SYS_SOCKETPAIR) {
            int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
            long rc = (sock_type != 0 && sock_type != SOCK_STREAM)
                ? unix_framed_recv(handle, st_flags, buf, len, flags, NULL,
                                   timeo_us_to_ns(rcv_timeo_us))
                : silt_sys_stream_io_timeout(
                    handle, st_flags, buf, len, 0, timeo_us_to_ns(rcv_timeo_us));
            silt_sys_fd_release(desc_idx);
            return rc;
        }
        silt_sys_fd_release(desc_idx);
        return silt_sys_read(fd, buf, len);
    }
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    int sock_id = (int)handle;
    int nonblock = (status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint64_t deadline = timeo_compute_deadline(timeo_us_to_ns(rcv_timeo_us));
    uint64_t arg1 = (uint64_t)((uint32_t)sock_id & 0xFFFFU)
                  | ((flags & MSG_PEEK) ? (1ULL << 16) : 0ULL);

    if (addr) {
        if ((rights & SILT_SOCK_FLAG_IPV6) != 0) {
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
                    silt_sys_fd_release(desc_idx);
                    return (long)copy;
                }
                if (rc == NEVA_STATUS_WOULD_BLOCK && !nonblock) {
                    if (deadline != NEVA_DEADLINE_INFINITE
                        && silt_sys_now_ns() >= deadline) {
                        silt_sys_fd_release(desc_idx);
                        return -EAGAIN;
                    }
                    if (tcpip_wait_event(
                            timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
                        silt_sys_fd_release(desc_idx);
                        return -EINTR;
                    }
                    continue;
                }
                silt_sys_fd_release(desc_idx);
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
                silt_sys_fd_release(desc_idx);
                return (long)copy;
            }
            if (rc == NEVA_STATUS_WOULD_BLOCK && !nonblock) {
                if (deadline != NEVA_DEADLINE_INFINITE
                    && silt_sys_now_ns() >= deadline) {
                    silt_sys_fd_release(desc_idx);
                    return -EAGAIN;
                }
                if (tcpip_wait_event(
                        timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
                    silt_sys_fd_release(desc_idx);
                    return -EINTR;
                }
                continue;
            }
            silt_sys_fd_release(desc_idx);
            return tcpip_errno(rc);
        }
    }

    if (len == 0) {
        silt_sys_fd_release(desc_idx);
        return 0;
    }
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
                silt_sys_fd_release(desc_idx);
                return -EAGAIN;
            }
            if (deadline != NEVA_DEADLINE_INFINITE
                && silt_sys_now_ns() >= deadline) {
                silt_sys_fd_release(desc_idx);
                return got > 0 ? (long)got : -EAGAIN;
            }
            if (tcpip_wait_event(
                    timeo_step_deadline(deadline, 500000000ULL), epoch) < 0) {
                silt_sys_fd_release(desc_idx);
                return got > 0 ? (long)got : -EINTR;
            }
            continue;
        }
        if (got > 0) break;
        silt_sys_fd_release(desc_idx);
        return tcpip_errno(rc);
    }
    silt_sys_fd_release(desc_idx);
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
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (msg->msg_iovlen > 0 && !msg->msg_iov) {
        silt_sys_fd_release(desc_idx);
        return -EFAULT;
    }
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t aux_handle = d->aux_handle;
    uint8_t sock_type = d->sock_type;
    int status_flags = d->status_flags;
    uint64_t snd_timeo_us = d->snd_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_NETLINK) {
        size_t total_len = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            total_len += msg->msg_iov[i].iov_len;
        }
        uint8_t* flat = total_len > 0U ? (uint8_t*)malloc(total_len) : NULL;
        if (total_len > 0U && !flat) {
            silt_sys_fd_release(desc_idx);
            return -ENOMEM;
        }
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0U) continue;
            memcpy(flat + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
            off += msg->msg_iov[i].iov_len;
        }
        long rc = silt_sys_netlink_write(d, flat ? (const void*)flat : "", total_len);
        free(flat);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind == SILT_SYS_UNIX_DGRAM) {
        size_t total_len = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            total_len += msg->msg_iov[i].iov_len;
        }
        uint8_t stack_buf[4096];
        uint8_t* heap_buf = NULL;
        uint8_t* flat = stack_buf;
        if (total_len > sizeof(stack_buf)) {
            heap_buf = (uint8_t*)malloc(total_len);
            if (!heap_buf) {
                silt_sys_fd_release(desc_idx);
                return -ENOMEM;
            }
            flat = heap_buf;
        }
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0U) continue;
            memcpy(flat + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
            off += msg->msg_iov[i].iov_len;
        }
        long rc = unix_dgram_send_packet(
            d, flat, total_len, flags,
            (const struct sockaddr*)msg->msg_name, msg->msg_namelen);
        free(heap_buf);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind == SILT_SYS_SOCKET) {
        silt_sys_fd_release(desc_idx);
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
    if (kind != SILT_SYS_SOCKETPAIR || !aux_handle) {
        silt_sys_fd_release(desc_idx);
        return -EPIPE;
    }

    int pass_fds[SILT_SCM_RIGHTS_MAX];
    size_t pass_count = 0;
    if (msg->msg_controllen > 0) {
        if (!msg->msg_control) {
            silt_sys_fd_release(desc_idx);
            return -EFAULT;
        }
        const uint8_t* ctrl_start = (const uint8_t*)msg->msg_control;
        const uint8_t* ctrl_end = ctrl_start + msg->msg_controllen;
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(msg);
             cmsg != NULL;
             cmsg = silt_cmsg_nxthdr(msg, cmsg)) {
            const uint8_t* cmsg_ptr = (const uint8_t*)cmsg;
            if (cmsg_ptr < ctrl_start || cmsg_ptr > ctrl_end
                || (size_t)(ctrl_end - cmsg_ptr) < sizeof(struct cmsghdr)) {
                silt_sys_fd_release(desc_idx);
                return -EINVAL;
            }
            if (cmsg->cmsg_len < CMSG_LEN(0)
                || cmsg->cmsg_len > (size_t)(ctrl_end - cmsg_ptr)) {
                silt_sys_fd_release(desc_idx);
                return -EINVAL;
            }
            if (cmsg->cmsg_level == SOL_SOCKET
                && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
                if ((data_len % sizeof(int)) != 0) {
                    silt_sys_fd_release(desc_idx);
                    return -EINVAL;
                }
                size_t nfds = data_len / sizeof(int);
                if (nfds > SILT_SCM_RIGHTS_MAX - pass_count) {
                    silt_sys_fd_release(desc_idx);
                    return -EINVAL;
                }
                if (data_len > 0) {
                    memcpy(pass_fds + pass_count, CMSG_DATA(cmsg), data_len);
                    pass_count += nfds;
                }
            } else {
                silt_sys_fd_release(desc_idx);
                return -ENOTSUP;
            }
        }
    }

    size_t total_iov_len = 0;
    if (msg->msg_iovlen > 0) {
        if (!msg->msg_iov) {
            silt_sys_fd_release(desc_idx);
            return -EFAULT;
        }
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            total_iov_len += msg->msg_iov[i].iov_len;
        }
    }
    SiltSysDesc* pass_descs[SILT_SCM_RIGHTS_MAX];
    int pass_idxs[SILT_SCM_RIGHTS_MAX];
    size_t acquired_pass = 0;
    for (size_t i = 0; i < pass_count; i++) {
        int pidx = -1;
        SiltSysDesc* t = silt_sys_fd_acquire(pass_fds[i], &pidx, NULL);
        if (!is_passable_fd(t)) {
            if (t) silt_sys_fd_release(pidx);
            for (size_t j = 0; j < acquired_pass; j++) {
                silt_sys_fd_release(pass_idxs[j]);
            }
            silt_sys_fd_release(desc_idx);
            return -EBADF;
        }
        pass_descs[i] = t;
        pass_idxs[acquired_pass++] = pidx;
    }
    uint32_t handle_rpc = (total_iov_len > 0U || (sock_type != 0 && sock_type != SOCK_STREAM))
        ? BYTE_STREAM_RPC_STAGE_HANDLE : BYTE_STREAM_RPC_SEND_HANDLE;
    for (size_t i = 0; i < pass_count; i++) {
        SiltSysDesc* t = pass_descs[i];
        uint64_t tag2 = 0;
        uint32_t h2 = 0;
        uint64_t tag1 = pack_fd_tag(t, &tag2, &h2);
        int64_t rc = (int64_t)sys_rpc(
            aux_handle, handle_rpc, t->handle, tag1);
        if (rc != NEVA_STATUS_OK) {
            if (handle_rpc == BYTE_STREAM_RPC_STAGE_HANDLE) {
                (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
            }
            for (size_t j = 0; j < acquired_pass; j++) {
                silt_sys_fd_release(pass_idxs[j]);
            }
            silt_sys_fd_release(desc_idx);
            if (rc == NEVA_STATUS_PEER_CLOSED && (flags & MSG_NOSIGNAL) == 0) {
                (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
            }
            return -silt_sys_status_errno((NevaStatus)rc);
        }
        if ((tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0) {
            rc = (int64_t)sys_rpc(
                aux_handle, handle_rpc, h2, tag2);
            if (rc != NEVA_STATUS_OK) {
                if (handle_rpc == BYTE_STREAM_RPC_STAGE_HANDLE) {
                    (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
                }
                for (size_t j = 0; j < acquired_pass; j++) {
                    silt_sys_fd_release(pass_idxs[j]);
                }
                silt_sys_fd_release(desc_idx);
                if (rc == NEVA_STATUS_PEER_CLOSED && (flags & MSG_NOSIGNAL) == 0) {
                    (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
                }
                return -silt_sys_status_errno((NevaStatus)rc);
            }
        }
    }
    for (size_t j = 0; j < acquired_pass; j++) {
        silt_sys_fd_release(pass_idxs[j]);
    }
    if (sock_type != 0 && sock_type != SOCK_STREAM) {
        int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
        int wr_mode = (flags & MSG_NOSIGNAL) ? 2 : 1;
        uint8_t stack_buf[4096];
        uint8_t* heap_buf = NULL;
        uint8_t* flat = stack_buf;
        if (total_iov_len > sizeof(stack_buf)) {
            heap_buf = (uint8_t*)malloc(total_iov_len);
            if (!heap_buf) {
                if (pass_count > 0U) {
                    (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
                }
                silt_sys_fd_release(desc_idx);
                return -ENOMEM;
            }
            flat = heap_buf;
        }
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0U) continue;
            memcpy(flat + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
            off += msg->msg_iov[i].iov_len;
        }
        long n = unix_framed_send(
            aux_handle, st_flags, flat, total_iov_len, wr_mode,
            timeo_us_to_ns(snd_timeo_us));
        free(heap_buf);
        if (n < 0 && pass_count > 0U) {
            (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
        }
        silt_sys_fd_release(desc_idx);
        return n;
    }
    if (total_iov_len == 0) {
        silt_sys_fd_release(desc_idx);
        return 0;
    }

    long total = 0;
    int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    int wr_mode = (flags & MSG_NOSIGNAL) ? 2 : 1;
    uint64_t snd_timeout_ns = timeo_us_to_ns(snd_timeo_us);
    uint64_t deadline = timeo_compute_deadline(snd_timeout_ns);
    if (msg->msg_iovlen > 1 && total_iov_len <= 4096U) {
        uint8_t bounce[4096];
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0) continue;
            memcpy(bounce + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
            off += msg->msg_iov[i].iov_len;
        }
        long n = silt_sys_stream_io_timeout(
            aux_handle, st_flags, bounce, off, wr_mode, snd_timeout_ns);
        if (n <= 0 && pass_count > 0) {
            (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
        }
        silt_sys_fd_release(desc_idx);
        return n;
    }
    for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len == 0) continue;
        uint64_t rem_ns = 0ULL;
        int io_flags = st_flags;
        if (deadline != NEVA_DEADLINE_INFINITE) {
            uint64_t now = silt_sys_now_ns();
            if (now >= deadline) {
                if (total > 0) break;
                if (pass_count > 0) {
                    (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
                }
                silt_sys_fd_release(desc_idx);
                return -EAGAIN;
            }
            rem_ns = deadline - now;
        }
        long n = silt_sys_stream_io_timeout(
            aux_handle, io_flags, msg->msg_iov[i].iov_base,
            msg->msg_iov[i].iov_len, wr_mode, rem_ns);
        if (n < 0) {
            if (total > 0) {
                silt_sys_fd_release(desc_idx);
                return total;
            }
            if (pass_count > 0) {
                (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
            }
            silt_sys_fd_release(desc_idx);
            return n;
        }
        total += n;
        if ((size_t)n < msg->msg_iov[i].iov_len) break;
    }
    if (total <= 0 && pass_count > 0) {
        (void)sys_rpc(aux_handle, BYTE_STREAM_RPC_DISCARD_STAGED, 0, 0);
    }
    silt_sys_fd_release(desc_idx);
    return total;
}

long silt_sys_recvmsg(int fd, struct msghdr* msg, int flags) {
    if (!msg) return -EFAULT;
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    msg->msg_flags = 0;
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint8_t sock_type = d->sock_type;
    int status_flags = d->status_flags;
    uint64_t rcv_timeo_us = d->rcv_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if (kind == SILT_SYS_NETLINK || kind == SILT_SYS_UNIX_DGRAM) {
        if (msg->msg_control) msg->msg_controllen = 0;
        size_t cap = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            cap += msg->msg_iov[i].iov_len;
        }
        uint8_t stack_buf[4096];
        uint8_t* heap_buf = NULL;
        uint8_t* flat = stack_buf;
        if (cap > sizeof(stack_buf)) {
            heap_buf = (uint8_t*)malloc(cap);
            if (!heap_buf) {
                silt_sys_fd_release(desc_idx);
                return -ENOMEM;
            }
            flat = heap_buf;
        }
        struct sockaddr* name = (struct sockaddr*)msg->msg_name;
        socklen_t namelen = name ? msg->msg_namelen : 0;
        int truncated = 0;
        long rc = 0;
        if (kind == SILT_SYS_NETLINK) {
            rc = silt_sys_netlink_read(d, flat, cap);
            if (rc >= 0 && name) {
                SiltSockaddrNl nl = { .nl_family = AF_NETLINK };
                socklen_t copy = namelen < sizeof(nl) ? namelen : (socklen_t)sizeof(nl);
                if (copy > 0U) memcpy(name, &nl, copy);
                msg->msg_namelen = sizeof(nl);
            }
        } else {
            rc = unix_dgram_recv_packet(
                d, flat, cap, flags, name, name ? &namelen : NULL, &truncated);
            if (rc >= 0 && name) msg->msg_namelen = namelen;
            if (truncated) msg->msg_flags |= MSG_TRUNC;
        }
        if (rc > 0) {
            size_t left = (size_t)rc < cap ? (size_t)rc : cap;
            size_t off = 0;
            for (size_t i = 0; i < (size_t)msg->msg_iovlen && left > 0U; i++) {
                size_t l = msg->msg_iov[i].iov_len;
                if (l == 0U) continue;
                size_t copy = left < l ? left : l;
                memcpy(msg->msg_iov[i].iov_base, flat + off, copy);
                off += copy;
                left -= copy;
            }
        }
        free(heap_buf);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (kind == SILT_SYS_SOCKET) {
        silt_sys_fd_release(desc_idx);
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
    if (kind != SILT_SYS_SOCKETPAIR || !handle) {
        silt_sys_fd_release(desc_idx);
        return -ENOTCONN;
    }

    long total = 0;
    int64_t last_q = -1;
    int st_flags = status_flags | ((flags & MSG_DONTWAIT) ? O_NONBLOCK : 0);
    uint64_t rcv_timeout_ns = timeo_us_to_ns(rcv_timeo_us);
    if (sock_type != 0 && sock_type != SOCK_STREAM) {
        size_t cap = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            cap += msg->msg_iov[i].iov_len;
        }
        uint8_t stack_buf[4096];
        uint8_t* heap_buf = NULL;
        uint8_t* flat = stack_buf;
        if (cap > sizeof(stack_buf)) {
            heap_buf = (uint8_t*)malloc(cap);
            if (!heap_buf) {
                silt_sys_fd_release(desc_idx);
                return -ENOMEM;
            }
            flat = heap_buf;
        }
        int truncated = 0;
        total = unix_framed_recv(
            handle, st_flags, flat, cap, flags, &truncated, rcv_timeout_ns);
        if (total < 0) {
            free(heap_buf);
            silt_sys_fd_release(desc_idx);
            return total;
        }
        if (truncated) msg->msg_flags |= MSG_TRUNC;
        size_t left = (size_t)total < cap ? (size_t)total : cap;
        size_t off = 0;
        for (size_t i = 0; i < (size_t)msg->msg_iovlen && left > 0U; i++) {
            size_t l = msg->msg_iov[i].iov_len;
            if (l == 0U) continue;
            size_t copy = left < l ? left : l;
            memcpy(msg->msg_iov[i].iov_base, flat + off, copy);
            off += copy;
            left -= copy;
        }
        free(heap_buf);
    } else {
        for (size_t i = 0; i < (size_t)msg->msg_iovlen; i++) {
            if (msg->msg_iov[i].iov_len == 0) continue;
            int io_flags = total > 0 ? (st_flags | O_NONBLOCK) : st_flags;
            uint64_t io_timeout = total > 0 ? 0ULL : rcv_timeout_ns;
            long n = silt_sys_stream_io_timeout(
                handle, io_flags, msg->msg_iov[i].iov_base,
                msg->msg_iov[i].iov_len, 0, io_timeout);
            if (n < 0) {
                if (total > 0) break;
                silt_sys_fd_release(desc_idx);
                return n;
            }
            total += n;
            if (n == 0 || (size_t)n < msg->msg_iov[i].iov_len) break;
            // Only query for handle boundary if another iovec remains (SILT-C14).
            if (i + 1U < (size_t)msg->msg_iovlen) {
                int64_t mid_q = (int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0);
                last_q = mid_q;
                if (mid_q >= 0
                    && ((uint64_t)mid_q & NEVA_BYTE_STREAM_AT_HANDLE_BOUNDARY) != 0) {
                    break;
                }
            }
        }
    }

    int64_t q = (last_q >= 0) ? last_q
        : (int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0);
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
                handle, BYTE_STREAM_RPC_RECV_HANDLE,
                (uint64_t)(uintptr_t)&tag1, 0);
            if (h1 <= 0) break;
            uint32_t h2 = 0;
            uint64_t tag2 = 0;
            if ((tag1 & SILT_SCM_TAG_TWO_ITEMS) != 0) {
                int64_t r2 = (int64_t)sys_rpc(
                    handle, BYTE_STREAM_RPC_RECV_HANDLE,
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
    silt_sys_fd_release(desc_idx);
    return total;
}

long silt_sys_shutdown(int fd, int how) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) {
        silt_sys_fd_release(desc_idx);
        return -EINVAL;
    }
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysKind kind = d->kind;
    if (kind != SILT_SYS_SOCKET && kind != SILT_SYS_SOCKETPAIR) {
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return -ENOTSOCK;
    }
    if (kind == SILT_SYS_SOCKETPAIR) {
        uint32_t close_r = 0, close_w = 0;
        if ((how == SHUT_RD || how == SHUT_RDWR) && d->handle) {
            close_r = d->handle;
            d->handle = 0;
        }
        if ((how == SHUT_WR || how == SHUT_RDWR) && d->aux_handle) {
            close_w = d->aux_handle;
            d->aux_handle = 0;
        }
        silt_sys_unlock(&g_silt_fd_lock);
        if (close_r) (void)sys_handle_close(close_r);
        if (close_w) (void)sys_handle_close(close_w);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    uint32_t handle = d->handle;
    silt_sys_unlock(&g_silt_fd_lock);
    uint32_t ep = tcpip_endpoint();
    if (!ep) {
        silt_sys_fd_release(desc_idx);
        return -EACCES;
    }
    int64_t rc = (int64_t)sys_ipc_call(
        ep, TCPIP_SHUTDOWN, (uint64_t)handle, (uint64_t)how, 0);
    silt_sys_fd_release(desc_idx);
    return tcpip_errno(rc);
}
