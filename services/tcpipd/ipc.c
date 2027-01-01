#include "tcpipd_internal.h"

typedef struct {
    uint32_t tgid;
    uint64_t start_time_ns;
} Port22Grant;

static Port22Grant g_port22_grant;

static int port22_has_listener(void) {
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            const Socket* s = &g_sockets[(word << 6) + bit];
            if (s->active && s->type == SOCK_STREAM
                && s->local_port == 22U
                && s->tcp_state == TCP_LISTEN) {
                return 1;
            }
        }
    }
    return 0;
}

void tcpip_grant_port22(uint32_t caller_tid) {
    if (caller_tid == 0) return;
    // Security invariant: always query fresh kernel identity for tcpip.sshd port-22 grant.
    TcpipCallerInfo info = { 0 };
    if (tcpip_lookup_caller_fresh(caller_tid, &info) != 0 || info.tgid == 0) {
        return;
    }
    // Never transfer or grant port-22 authority while sshd is actively listening
    // on port 22, so child shells forked by sshd cannot acquire the grant.
    if (port22_has_listener()) {
        return;
    }
    g_port22_grant.tgid = info.tgid;
    g_port22_grant.start_time_ns = info.start_time_ns;
}

static int tcpip_caller_has_port22_grant(const TcpipCallerInfo* caller) {
    if (!caller || caller->tgid == 0 || g_port22_grant.tgid == 0) return 0;
    return g_port22_grant.tgid == caller->tgid
        && g_port22_grant.start_time_ns == caller->start_time_ns;
}

static void caller_identity(uint32_t tid, uint32_t* out_tgid, uint32_t* out_uid) {
    TcpipCallerInfo info;
    if (tcpip_lookup_caller(tid, &info) == 0) {
        if (out_tgid) *out_tgid = info.tgid;
        if (out_uid) *out_uid = info.uid;
    } else {
        if (out_tgid) *out_tgid = tid;
        if (out_uid) *out_uid = UINT32_MAX;
    }
}

static void socket_add_owner(Socket* s, uint32_t tgid) {
    if (!s || tgid == 0) return;
    for (uint8_t i = 0; i < s->owner_count && i < SOCKET_MAX_OWNERS; i++) {
        if (s->owners[i] == tgid) return;
    }
    if (s->owner_count < SOCKET_MAX_OWNERS) {
        s->owners[s->owner_count++] = tgid;
    }
}

static int socket_owners_contain(const Socket* s, uint32_t tgid) {
    for (uint8_t i = 0; i < s->owner_count && i < SOCKET_MAX_OWNERS; i++) {
        if (s->owners[i] == tgid) return 1;
    }
    return 0;
}

static int socket_authorize(Socket* s, uint32_t caller_tid) {
    if (!s || !s->active || caller_tid == 0) return 0;
    // Fast path 1: creator thread or primary owner tgid.
    if (caller_tid == s->owner_tid || caller_tid == s->owner_tgid) {
        return 1;
    }
    uint64_t now = tcpip_uptime_ms();
    // Fast path 2 (SILT-C16): per-socket cached sibling TID with bounded TTL.
    if (caller_tid == s->last_auth_tid
        && now >= s->last_auth_ms
        && (now - s->last_auth_ms) <= TCPIP_PROC_CACHE_TTL_MS) {
        return 1;
    }
    if (socket_owners_contain(s, caller_tid)) return 1;

    // Cached path: 64-entry TID->TGID cache in net_ring.c (0 syscalls on hit).
    TcpipCallerInfo info;
    int from_cache = 0;
    int found = (tcpip_lookup_caller_ex(caller_tid, &info, &from_cache) == 0);
    if (found && socket_owners_contain(s, info.tgid)) {
        s->last_auth_tid = caller_tid;
        s->last_auth_ms = now;
        return 1;
    }

    // Mismatch or miss: invalidate & refresh fresh before rejecting or checking
    // descendant inheritance (guarantees freshness without double PROC_LIST_EX).
    if (from_cache) {
        tcpip_proc_cache_invalidate(caller_tid);
        found = (tcpip_lookup_caller_fresh(caller_tid, &info) == 0);
        if (found && socket_owners_contain(s, info.tgid)) {
            s->last_auth_tid = caller_tid;
            s->last_auth_ms = now;
            return 1;
        }
    }

    if (found && s->inheritable) {
        uint32_t child_tgid = 0;
        // Walk parent chain using O(1) SYSTEM_RPC_PROC_INFO_SINGLE queries from fresh info.
        if (tcpip_is_descendant_of_owners_info(
                &info, s->owners, s->owner_count, &child_tgid)) {
            socket_add_owner(s, child_tgid);
            s->last_auth_tid = caller_tid;
            s->last_auth_ms = now;
            return 1;
        }
    }
    return 0;
}

static Socket* socket_resolve(uint64_t raw_id, uint32_t caller_tid) {
    if (raw_id > 0xFFFFU) return NULL;
    int idx = (int)(raw_id & SOCKET_ID_IDX_MASK);
    uint8_t gen = (uint8_t)((raw_id >> SOCKET_ID_IDX_BITS) & SOCKET_ID_GEN_MASK);
    if (idx < 0 || idx >= MAX_SOCKETS || gen == 0) return NULL;
    Socket* s = &g_sockets[idx];
    if (!s->active || s->generation != gen) return NULL;
    if (!socket_authorize(s, caller_tid)) return NULL;
    return s;
}

static int socket_alloc(void) {
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t free_bits = ~g_active_sock_mask[word];
        if (free_bits != 0ULL) {
            return (word << 6) + __builtin_ctzll(free_bits);
        }
    }
    int victim = -1;
    uint64_t earliest = UINT64_MAX;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        const Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM && s->refcount == 0
            && s->tcp_state == TCP_TIME_WAIT
            && s->retransmit_time < earliest) {
            earliest = s->retransmit_time;
            victim = i;
        }
    }
    if (victim >= 0) {
        tcpip_socket_teardown(&g_sockets[victim]);
        return victim;
    }
    return -1;
}

static void abort_pending_children(Socket* ls) {
    if (!ls) return;
    for (int i = 0; i < ls->pending_count; i++) {
        int cidx = ls->pending[i];
        if (cidx < 0 || cidx >= MAX_SOCKETS || !g_sockets[cidx].active) continue;
        Socket* child = &g_sockets[cidx];
        if (child->tcp_state == TCP_SYN_RECEIVED
            || child->tcp_state == TCP_ESTABLISHED
            || child->tcp_state == TCP_CLOSE_WAIT) {
            tcpip_tcp_send_sock_rst(child, child->seq_num);
        }
        child->parent_idx = -1;
        tcpip_socket_teardown(child);
    }
    ls->pending_count = 0;
}

static int bind_priv_port_allowed(const Socket* s, uint16_t port,
                                  uint32_t caller_tid, uint32_t* caller_uid_out,
                                  int* have_uid_out) {
    // Fast path for unprivileged/ephemeral binds: avoid PROC_LIST_EX unless
    // an actual SO_REUSEADDR conflict needs caller_uid (SILT-C16).
    if (port == 0 || port >= 1024U) {
        if (have_uid_out) *have_uid_out = 0;
        if (caller_uid_out) *caller_uid_out = UINT32_MAX;
        return 1;
    }
    // Privileged port (< 1024): always check fresh live kernel credentials & port-22 grant (SN-NET-01).
    TcpipCallerInfo caller = { 0 };
    int have_caller = (tcpip_lookup_caller_fresh(caller_tid, &caller) == 0);
    uint32_t caller_uid = have_caller ? caller.uid : UINT32_MAX;
    if (caller_uid_out) *caller_uid_out = caller_uid;
    if (have_uid_out) *have_uid_out = 1;
    if (have_caller && caller_uid == 0U) return 1;
    if (s->type == SOCK_STREAM && port == 22U
        && have_caller && tcpip_caller_has_port22_grant(&caller)) {
        return 1;
    }
    return 0;
}

static uint32_t bind_lazy_caller_uid(const Socket* s, uint32_t caller_tid,
                                     uint32_t* cached_uid, int* have_uid) {
    if (*have_uid) return *cached_uid;
    if (caller_tid == s->owner_tid && s->owner_uid != UINT32_MAX) {
        *cached_uid = s->owner_uid;
    } else {
        uint32_t uid = UINT32_MAX;
        caller_identity(caller_tid, NULL, &uid);
        *cached_uid = uid;
    }
    *have_uid = 1;
    return *cached_uid;
}

static int bind_check_reuse(const Socket* s, const Socket* other,
                            int exact_addr_match, uint32_t caller_tid,
                            uint32_t* caller_uid_io, int* have_uid_io) {
    if (s->type == SOCK_STREAM) {
        if (s->reuseaddr && other->tcp_state == TCP_TIME_WAIT) return 1;
        if (s->reuseaddr && other->reuseaddr
            && !exact_addr_match
            && other->tcp_state != TCP_LISTEN) {
            uint32_t uid = bind_lazy_caller_uid(s, caller_tid, caller_uid_io, have_uid_io);
            if (uid == 0U || other->owner_uid == uid) return 1;
        }
        return 0;
    }
    if (s->reuseaddr && other->reuseaddr) {
        uint32_t uid = bind_lazy_caller_uid(s, caller_tid, caller_uid_io, have_uid_io);
        if (uid == 0U || other->owner_uid == uid) return 1;
    }
    return 0;
}

void tcpip_handle_request(IpcMessage* msg) {
    uint32_t method = msg->method;
    uint8_t* ipc_buf = (uint8_t*)USER_IPCBUF_BASE;
    if (msg->handle != 0 && method != TCPIP_RENDEZVOUS_REGISTER) {
        (void)sys_handle_close(msg->handle);
    }

    switch (method) {
    case TCPIP_SOCKET: {
        int type = (int)msg->arg0;
        if (type != SOCK_STREAM && type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        int idx = socket_alloc();
        if (idx < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED, 0);
            return;
        }
        uint32_t tgid = msg->from_pid;
        uint32_t uid = UINT32_MAX;
        caller_identity(msg->from_pid, &tgid, &uid);

        uint8_t next_gen = g_slot_gen[idx] >= SOCKET_ID_GEN_MAX
            ? 1U : (uint8_t)(g_slot_gen[idx] + 1U);
        g_slot_gen[idx] = next_gen;

        Socket* s = &g_sockets[idx];
        memset(s, 0, sizeof(*s));
        s->active = 1;
        s->refcount = 1;
        s->generation = next_gen;
        s->type = (uint8_t)type;
        s->family = TCPIP_AF_INET;
        s->owner_tid = msg->from_pid;
        s->owner_tgid = tgid;
        s->owner_uid = uid;
        s->owners[0] = tgid;
        s->owner_count = 1;
        s->hash_next = -1;
        s->parent_idx = -1;
        s->udp_head = -1;
        s->udp_tail = -1;
        s->ooo_head = -1;
        s->tcp_state = (type == SOCK_STREAM) ? TCP_CLOSED : 0;
        tcpip_mask_set(g_active_sock_mask, idx);
        sys_ipc_reply((uint64_t)socket_encode_id(idx, next_gen), 0);
        break;
    }

    case TCPIP_BIND: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (s->type == SOCK_STREAM && s->tcp_state != TCP_CLOSED) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        int idx = tcpip_socket_index(s);
        uint32_t ip = (uint32_t)(msg->arg1 >> 32);
        uint16_t port = (uint16_t)(msg->arg1 & 0xFFFFU);

        // Require euid == 0 to bind privileged ports < 1024 (SN-NET-01),
        // except TCP port 22 for holders of the dedicated tcpip.sshd remote.
        uint32_t caller_uid = UINT32_MAX;
        int have_uid = 0;
        if (!bind_priv_port_allowed(s, port, msg->from_pid, &caller_uid, &have_uid)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }

        if (port == 0) port = tcpip_alloc_ephemeral_port();

        // Consistent SO_REUSEADDR conflict enforcement (SN-NET-01), including
        // dual-stack AF_INET6 sockets listening on the same port.
        for (int word = 0; word < SOCK_MASK_WORDS; word++) {
            uint64_t bits = g_active_sock_mask[word];
            while (bits) {
                int bit = __builtin_ctzll(bits);
                bits &= bits - 1ULL;
                int i = (word << 6) + bit;
                if (i == idx || !g_sockets[i].active || g_sockets[i].type != s->type
                    || g_sockets[i].local_port != port) {
                    continue;
                }
                const Socket* other = &g_sockets[i];
                int ip_overlap = 0;
                int exact_match = 0;
                if (other->family != TCPIP_AF_INET6) {
                    ip_overlap = (other->local_ip == 0 || ip == 0 || other->local_ip == ip);
                    exact_match = (other->local_ip == ip);
                } else if (!other->v6only) {
                    uint32_t mapped = 0;
                    if (net_ipv6_is_unspec(other->local_ip6)) {
                        ip_overlap = 1;
                        exact_match = (ip == 0);
                    } else if (net_ipv6_is_v4mapped(other->local_ip6, &mapped)) {
                        ip_overlap = (ip == 0 || mapped == ip);
                        exact_match = (mapped == ip);
                    }
                }
                if (!ip_overlap) continue;
                if (!bind_check_reuse(s, other, exact_match, msg->from_pid,
                                      &caller_uid, &have_uid)) {
                    sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ALREADY_EXISTS, 0);
                    return;
                }
            }
        }

        s->local_ip = ip;
        s->local_port = port;
        net_ipv6_from_v4mapped(ip, s->local_ip6);
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_LISTEN: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (s->type != SOCK_STREAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        if (s->tcp_state != TCP_CLOSED && s->tcp_state != TCP_LISTEN) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        s->tcp_state = TCP_LISTEN;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ACCEPT: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (s->tcp_state != TCP_LISTEN) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        int ready_pos = -1;
        for (int i = 0; i < s->pending_count; i++) {
            int cidx = s->pending[i];
            if (cidx >= 0 && cidx < MAX_SOCKETS && g_sockets[cidx].active
                && g_sockets[cidx].tcp_state != TCP_SYN_RECEIVED) {
                ready_pos = i;
                break;
            }
        }
        if (ready_pos < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int new_idx = s->pending[ready_pos];
        for (int i = ready_pos + 1; i < s->pending_count; i++) {
            s->pending[i - 1] = s->pending[i];
        }
        s->pending_count--;

        Socket* child = &g_sockets[new_idx];
        uint32_t tgid = msg->from_pid;
        uint32_t uid = UINT32_MAX;
        caller_identity(msg->from_pid, &tgid, &uid);
        child->parent_idx = -1;
        child->owner_tid = msg->from_pid;
        child->owner_tgid = tgid;
        child->owner_uid = uid;
        child->owners[0] = tgid;
        child->owner_count = 1;
        child->inheritable = 0;
        child->last_auth_tid = 0;
        child->last_auth_ms = 0;

        sys_ipc_reply((uint64_t)socket_encode_id(new_idx, child->generation), 0);
        break;
    }

    case TCPIP_CONNECT: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t dst_ip = (uint32_t)(msg->arg1 >> 32);
        uint16_t dst_port = (uint16_t)(msg->arg1 & 0xFFFFU);
        if (s->type == SOCK_DGRAM && dst_ip == 0 && dst_port == 0) {
            s->remote_ip = 0;
            s->remote_port = 0;
            sys_ipc_reply(0, 0);
            return;
        }
        if (dst_port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (dst_ip == 0) dst_ip = pack_ip(127, 0, 0, 1);
        if (s->type == SOCK_DGRAM) {
            s->remote_ip = dst_ip;
            s->remote_port = dst_port;
            if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
            sys_ipc_reply(0, 0);
            return;
        }
        // Reject TCPIP_CONNECT unless TCP socket is in TCP_CLOSED (SN-NET-04).
        if (s->tcp_state != TCP_CLOSED) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        s->remote_ip = dst_ip;
        s->remote_port = dst_port;
        if (s->local_ip == 0) {
            s->local_ip = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
        }
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        s->last_error = 0;
        s->send_buf_head = 0;
        s->send_buf_len = 0;
        s->recv_buf_head = 0;
        s->recv_buf_len = 0;
        tcpip_free_ooo_queue(s);
        tcpip_socket_init_tcp_cc(s);
        s->retransmit_count = 0;

        uint32_t isn = tcpip_generate_isn(s->local_ip, s->local_port, dst_ip, dst_port);
        uint64_t now = tcpip_uptime_ms();
        s->tcp_state = TCP_SYN_SENT;
        s->seq_num = isn + 1U;
        s->send_una_seq = s->seq_num;
        s->retransmit_time = now + TCP_RTO_INIT_MS;
        s->rtt_measuring = 1;
        s->rtt_seq = isn;
        s->rtt_time = now;

        tcpip_tcp_hash_add(s);
        tcpip_tcp_send_sock_segment_win(s, isn, 0, TCP_SYN, NULL, 0,
                                        (uint16_t)TCP_WINDOW);
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SEND: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t data_len = msg->buf_len;
        if (data_len > TCPIP_IPC_MAX_BUF) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->type == SOCK_DGRAM) {
            if (s->remote_port == 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_STATE, 0);
                return;
            }
            if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
            int rc = s->peer_is_v6
                ? tcpip_udp6_send_packet(s->local_ip6, s->remote_ip6,
                                         s->local_port, s->remote_port,
                                         ipc_buf, data_len)
                : tcpip_udp_send_packet(s->remote_ip, s->local_port, s->remote_port,
                                        ipc_buf, data_len);
            if (rc < 0) {
                sys_ipc_reply((uint64_t)(int64_t)rc, 0);
                return;
            }
            sys_ipc_reply((uint64_t)data_len, 0);
            return;
        }
        if (s->shut_wr
            || (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT)) {
            sys_ipc_reply((uint64_t)(int64_t)(s->last_error ? s->last_error
                                                            : NEVA_STATUS_PEER_CLOSED), 0);
            return;
        }
        uint32_t free_space = SOCK_BUF_CAP - s->send_buf_len;
        if (free_space == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        uint32_t accept = data_len <= free_space ? data_len : free_space;
        if (accept > 0) {
            if (tcpip_ensure_send_buf(s) < 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
                return;
            }
            tcpip_ring_write(s->send_buf, s->send_buf_head, s->send_buf_len,
                             ipc_buf, accept);
            s->send_buf_len += accept;
            uint32_t mss = s->peer_mss ? (uint32_t)s->peer_mss
                : (s->peer_is_v6 ? TCP_MSS_V6 : TCP_MSS);
            // Flush trailing partial segments for multi-segment writes and
            // 4,000 B IPC chunk boundaries (SILT-C17).
            int allow_tail = (accept >= mss) || s->last_ipc_full_chunk;
            s->last_ipc_full_chunk = (data_len >= TCPIP_IPC_CLIENT_CHUNK) ? 1 : 0;
            tcpip_tcp_transmit_ex(s, allow_tail);
        }
        sys_ipc_reply((uint64_t)accept, 0);
        break;
    }

    case TCPIP_RECV: {
        uint64_t raw_id = msg->arg1 & 0xFFFFU;
        int peek = (int)((msg->arg1 >> 16) & 1U);
        Socket* s = socket_resolve(raw_id, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t req_len = msg->buf_len;
        if (req_len > TCPIP_IPC_MAX_BUF) req_len = TCPIP_IPC_MAX_BUF;

        if (s->type == SOCK_DGRAM) {
            if (s->udp_head < 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
                return;
            }
            int slot_idx = s->udp_head;
            UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
            uint32_t copy_len = pkt->len <= req_len ? pkt->len : req_len;
            if (copy_len > 0) memcpy(ipc_buf, pkt->data, copy_len);
            if (!peek) {
                s->udp_head = pkt->next;
                if (s->udp_head < 0) s->udp_tail = -1;
                s->udp_count--;
                tcpip_udp_slot_free(slot_idx);
            }
            sys_ipc_reply((uint64_t)copy_len, 0);
            return;
        }
        if (s->recv_buf_len > 0 && s->recv_buf) {
            uint32_t old_win = tcpip_socket_window(s);
            uint32_t copy_len = s->recv_buf_len <= req_len ? s->recv_buf_len : req_len;
            if (copy_len > 0) {
                tcpip_ring_read_at(s->recv_buf, s->recv_buf_head, 0,
                                   ipc_buf, copy_len);
            }
            if (!peek && copy_len > 0) {
                // O(1) circular ring consume + head reset when empty (SILT-H32).
                s->recv_buf_len -= copy_len;
                if (s->recv_buf_len == 0) {
                    s->recv_buf_head = 0;
                } else {
                    s->recv_buf_head = (s->recv_buf_head + copy_len) & SOCK_BUF_MASK;
                }
                uint32_t new_win = tcpip_socket_window(s);
                if ((s->tcp_state == TCP_ESTABLISHED
                     || s->tcp_state == TCP_FIN_WAIT_1
                     || s->tcp_state == TCP_FIN_WAIT_2)
                    && ((old_win < (TCP_WINDOW / 2U) && new_win >= (TCP_WINDOW / 2U))
                        || (old_win < TCP_MSS && new_win >= TCP_MSS)
                        || (s->recv_buf_len == 0 && old_win < (TCP_WINDOW - TCP_MSS)))) {
                    tcpip_tcp_send_sock_ack(s);
                }
            }
            sys_ipc_reply((uint64_t)copy_len, 0);
            return;
        }
        if (s->last_error != 0) {
            sys_ipc_reply((uint64_t)(int64_t)s->last_error, 0);
            return;
        }
        if (s->shut_rd || s->tcp_state == TCP_CLOSE_WAIT
            || s->tcp_state == TCP_LAST_ACK || s->tcp_state == TCP_TIME_WAIT
            || s->tcp_state == TCP_CLOSED) {
            sys_ipc_reply(0, 0);
            return;
        }
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
        break;
    }

    case TCPIP_CLOSE: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (s->refcount > 1U) {
            s->refcount--;
            sys_ipc_reply(0, 0);
            return;
        }
        s->refcount = 0;
        s->last_auth_tid = 0;
        s->last_auth_ms = 0;
        tcpip_free_ooo_queue(s);
        if (s->type == SOCK_DGRAM) {
            tcpip_notify_socket_now(s);
            tcpip_socket_teardown(s);
            sys_ipc_reply(0, 0);
            return;
        }
        if (s->tcp_state == TCP_LISTEN) {
            // Free/abort all queued pending[] child sockets on listener close (SN-NET-04).
            abort_pending_children(s);
            tcpip_notify_socket_now(s);
            tcpip_socket_teardown(s);
            sys_ipc_reply(0, 0);
            return;
        }
        // Release receive buffer eagerly back to slab pool (SILT-H32).
        tcpip_release_recv_buf(s);
        uint64_t now = tcpip_uptime_ms();
        if (s->tcp_state == TCP_ESTABLISHED) {
            if (!s->shut_wr) {
                s->shut_wr = 1;
                s->fin_pending = 1;
                tcpip_tcp_transmit_ex(s, 1);
            }
            s->tcp_state = TCP_FIN_WAIT_1;
            s->linger_deadline = now + 3000U;
            if (s->retransmit_time == 0) {
                s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
            }
            tcpip_notify_socket(s);
        } else if (s->tcp_state == TCP_CLOSE_WAIT) {
            if (!s->shut_wr) {
                s->shut_wr = 1;
                s->fin_pending = 1;
                tcpip_tcp_transmit_ex(s, 1);
            }
            s->tcp_state = TCP_LAST_ACK;
            s->linger_deadline = now + 3000U;
            if (s->retransmit_time == 0) {
                s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
            }
            tcpip_notify_socket(s);
        } else if (s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2
                   || s->tcp_state == TCP_CLOSING || s->tcp_state == TCP_LAST_ACK) {
            s->linger_deadline = now + 3000U;
            tcpip_notify_socket(s);
        } else if (s->tcp_state != TCP_TIME_WAIT) {
            tcpip_notify_socket_now(s);
            tcpip_socket_teardown(s);
        } else {
            // TIME_WAIT with refcount == 0: return send_buf to pool immediately.
            tcpip_release_send_buf(s);
            tcpip_notify_socket(s);
        }
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SENDTO: {
        uint64_t packed = msg->arg1;
        uint64_t raw_id = (packed >> 16) & 0xFFFFU;
        uint32_t dst_ip = (uint32_t)(packed >> 32);
        uint16_t dst_port = (uint16_t)(packed & 0xFFFFU);
        Socket* s = socket_resolve(raw_id, msg->from_pid);
        if (!s || s->type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (dst_port == 0 || msg->buf_len > TCPIP_IPC_MAX_BUF) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        int rc = tcpip_udp_send_packet(dst_ip, s->local_port, dst_port,
                                       ipc_buf, msg->buf_len);
        if (rc < 0) {
            sys_ipc_reply((uint64_t)(int64_t)rc, 0);
            return;
        }
        sys_ipc_reply((uint64_t)msg->buf_len, 0);
        break;
    }

    case TCPIP_RECVFROM: {
        uint64_t raw_id = msg->arg1 & 0xFFFFU;
        int peek = (int)((msg->arg1 >> 16) & 1U);
        Socket* s = socket_resolve(raw_id, msg->from_pid);
        if (!s || s->type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t req_len = msg->buf_len;
        if (req_len > TCPIP_IPC_MAX_BUF) req_len = TCPIP_IPC_MAX_BUF;
        if (req_len < sizeof(NevaTcpipUdpHeaderV1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->udp_head < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int slot_idx = s->udp_head;
        UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
        uint32_t max_payload = req_len - (uint32_t)sizeof(NevaTcpipUdpHeaderV1);
        uint32_t copy_len = pkt->len <= max_payload ? pkt->len : max_payload;
        NevaTcpipUdpHeaderV1 hdr = {
            .src_ip = pkt->src_ip,
            .src_port = pkt->src_port,
            .data_len = pkt->len,
        };
        memcpy(ipc_buf, &hdr, sizeof(hdr));
        if (copy_len > 0) memcpy(ipc_buf + sizeof(hdr), pkt->data, copy_len);
        if (!peek) {
            s->udp_head = pkt->next;
            if (s->udp_head < 0) s->udp_tail = -1;
            s->udp_count--;
            tcpip_udp_slot_free(slot_idx);
        }
        sys_ipc_reply((uint64_t)copy_len, 0);
        break;
    }

    case TCPIP_GETADDR:
        sys_ipc_reply((uint64_t)g_ip, 0);
        break;

    case TCPIP_GETMAC:
        sys_ipc_reply(((uint64_t)g_mac[0] << 40) | ((uint64_t)g_mac[1] << 32)
                     | ((uint64_t)g_mac[2] << 24) | ((uint64_t)g_mac[3] << 16)
                     | ((uint64_t)g_mac[4] << 8) | (uint64_t)g_mac[5], 0);
        break;

    case TCPIP_POLL: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)TCPIP_READY_ERR, 0);
            return;
        }
        sys_ipc_reply((uint64_t)tcpip_socket_ready_mask(s), 0);
        break;
    }

    case TCPIP_SHUTDOWN: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        int how = (int)msg->arg1;
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (how == 0 || how == 2) s->shut_rd = 1;
        if ((how == 1 || how == 2) && !s->shut_wr) {
            s->shut_wr = 1;
            if (s->type == SOCK_STREAM
                && (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)) {
                s->fin_pending = 1;
                tcpip_tcp_transmit_ex(s, 1);
                s->tcp_state = (s->tcp_state == TCP_ESTABLISHED)
                    ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
            }
        }
        tcpip_notify_socket(s);
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_GETSOCKNAME: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t ip = s->local_ip ? s->local_ip : g_ip;
        sys_ipc_reply(((uint64_t)ip << 32) | (uint64_t)s->local_port, 0);
        break;
    }

    case TCPIP_GETPEERNAME: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (s->remote_port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        sys_ipc_reply(((uint64_t)s->remote_ip << 32) | (uint64_t)s->remote_port, 0);
        break;
    }

    case TCPIP_GETSTATE: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint64_t val = ((uint64_t)(uint32_t)s->last_error << 32)
                     | (uint32_t)s->tcp_state;
        if ((msg->arg1 & TCPIP_GETSTATE_FLAG_CLEAR_ERROR) != 0ULL) {
            s->last_error = 0;
        }
        sys_ipc_reply(val, 0);
        break;
    }

    case TCPIP_GETTYPE: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        sys_ipc_reply((uint64_t)s->type, 0);
        break;
    }

    case TCPIP_DUP_EVENT: {
        // Supports persistent per-socket wait event when arg0 != 0 (encoded sock_id)
        // and persistent per-process wait event when arg0 == 0 (SILT-H31 / SILT-C16).
        uint32_t dup = 0;
        if (msg->arg0 != 0) {
            Socket* s = socket_resolve(msg->arg0, msg->from_pid);
            if (!s) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
                return;
            }
            dup = tcpip_dup_socket_event(s);
        } else {
            uint32_t tgid = msg->from_pid;
            caller_identity(msg->from_pid, &tgid, NULL);
            dup = tcpip_dup_pid_event(tgid);
        }
        if (!dup) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            return;
        }
        sys_ipc_reply(0, dup);
        (void)sys_handle_close(dup);
        break;
    }

    case TCPIP_GETDNS:
        sys_ipc_reply((uint64_t)g_dns_ip, 0);
        break;

    case TCPIP_SETOPT: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t opt = (uint32_t)(msg->arg1 >> 32);
        uint32_t val = (uint32_t)(msg->arg1 & 0xFFFFFFFFU);
        if (opt == TCPIP_OPT_REUSEADDR) {
            s->reuseaddr = val ? 1 : 0;
        } else if (opt == TCPIP_OPT_NODELAY) {
            s->nodelay = val ? 1 : 0;
            if (s->nodelay && s->type == SOCK_STREAM && s->send_buf_len > s->snd_nxt_off) {
                tcpip_tcp_transmit_ex(s, 1);
            }
        } else if (opt == TCPIP_OPT_IPV6_V6ONLY) {
            if (s->family != TCPIP_AF_INET6 || s->local_port != 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
                return;
            }
            s->v6only = val ? 1 : 0;
        }
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ADDREF: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        // Prevent uint16_t refcount overflow (SN-NET-08).
        if (s->refcount == UINT16_MAX) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_OVERFLOW, 0);
            return;
        }
        s->refcount++;
        s->inheritable = 1;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_RENDEZVOUS_REGISTER: {
        uint32_t tgid = msg->from_pid;
        caller_identity(msg->from_pid, &tgid, NULL);
        int64_t rc = tcpip_rendezvous_register(
            tgid, msg->arg0, msg->arg1, msg->handle);
        sys_ipc_reply((uint64_t)rc, 0);
        break;
    }

    case TCPIP_RENDEZVOUS_LOOKUP: {
        uint32_t dup = NEVA_INVALID_HANDLE;
        int64_t rc = tcpip_rendezvous_lookup(msg->arg0, msg->arg1, &dup);
        sys_ipc_reply((uint64_t)rc, dup);
        if (dup) (void)sys_handle_close(dup);
        break;
    }

    case TCPIP_RENDEZVOUS_UNREGISTER: {
        uint32_t tgid = msg->from_pid;
        caller_identity(msg->from_pid, &tgid, NULL);
        int64_t rc = tcpip_rendezvous_unregister(tgid, msg->arg0, msg->arg1);
        sys_ipc_reply((uint64_t)rc, 0);
        break;
    }

    case TCPIP_SOCKET6: {
        int type = (int)msg->arg0;
        uint32_t flags = (uint32_t)msg->arg1;
        if (type != SOCK_STREAM && type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        int idx = socket_alloc();
        if (idx < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED, 0);
            return;
        }
        uint32_t tgid = msg->from_pid;
        uint32_t uid = UINT32_MAX;
        caller_identity(msg->from_pid, &tgid, &uid);

        uint8_t next_gen = g_slot_gen[idx] >= SOCKET_ID_GEN_MAX
            ? 1U : (uint8_t)(g_slot_gen[idx] + 1U);
        g_slot_gen[idx] = next_gen;

        Socket* s = &g_sockets[idx];
        memset(s, 0, sizeof(*s));
        s->active = 1;
        s->refcount = 1;
        s->generation = next_gen;
        s->type = (uint8_t)type;
        s->family = TCPIP_AF_INET6;
        s->v6only = (flags & 1U) ? 1 : 0;
        s->owner_tid = msg->from_pid;
        s->owner_tgid = tgid;
        s->owner_uid = uid;
        s->owners[0] = tgid;
        s->owner_count = 1;
        s->hash_next = -1;
        s->parent_idx = -1;
        s->udp_head = -1;
        s->udp_tail = -1;
        s->ooo_head = -1;
        s->tcp_state = (type == SOCK_STREAM) ? TCP_CLOSED : 0;
        tcpip_mask_set(g_active_sock_mask, idx);
        sys_ipc_reply((uint64_t)socket_encode_id(idx, next_gen), 0);
        break;
    }

    case TCPIP_BIND6: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len != sizeof(TcpipAddr6V1)
            || (s->type == SOCK_STREAM && s->tcp_state != TCP_CLOSED)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        TcpipAddr6V1 req;
        memcpy(&req, ipc_buf, sizeof(req));
        uint16_t port = req.port;

        uint32_t mapped_v4 = 0;
        int is_v4m = net_ipv6_is_v4mapped(req.addr, &mapped_v4);
        int is_unspec = net_ipv6_is_unspec(req.addr);
        if (is_v4m && s->v6only) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        if (!is_unspec && !is_v4m && !tcpip_ipv6_is_own_addr(req.addr)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }

        uint32_t caller_uid = UINT32_MAX;
        int have_uid = 0;
        if (!bind_priv_port_allowed(s, port, msg->from_pid, &caller_uid, &have_uid)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }
        if (port == 0) port = tcpip_alloc_ephemeral_port();

        int idx = tcpip_socket_index(s);
        for (int word = 0; word < SOCK_MASK_WORDS; word++) {
            uint64_t bits = g_active_sock_mask[word];
            while (bits) {
                int bit = __builtin_ctzll(bits);
                bits &= bits - 1ULL;
                int i = (word << 6) + bit;
                if (i == idx || !g_sockets[i].active || g_sockets[i].type != s->type
                    || g_sockets[i].local_port != port) {
                    continue;
                }
                const Socket* other = &g_sockets[i];
                int overlap = 0;
                int exact = 0;
                if (other->family == TCPIP_AF_INET6) {
                    int other_unspec = net_ipv6_is_unspec(other->local_ip6);
                    overlap = (is_unspec || other_unspec
                               || memcmp(req.addr, other->local_ip6, 16) == 0);
                    exact = (memcmp(req.addr, other->local_ip6, 16) == 0);
                } else if (!s->v6only && (is_unspec || is_v4m)) {
                    uint32_t bind_v4 = is_v4m ? mapped_v4 : 0U;
                    overlap = (bind_v4 == 0U || other->local_ip == 0U
                               || bind_v4 == other->local_ip);
                    exact = (bind_v4 == other->local_ip);
                }
                if (!overlap) continue;
                if (!bind_check_reuse(s, other, exact, msg->from_pid,
                                      &caller_uid, &have_uid)) {
                    sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ALREADY_EXISTS, 0);
                    return;
                }
            }
        }

        memcpy(s->local_ip6, req.addr, 16);
        s->local_ip = is_v4m ? mapped_v4 : 0U;
        s->local_port = port;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_CONNECT6: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len != sizeof(TcpipAddr6V1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        TcpipAddr6V1 req;
        memcpy(&req, ipc_buf, sizeof(req));
        if (s->type == SOCK_DGRAM && net_ipv6_is_unspec(req.addr) && req.port == 0) {
            memset(s->remote_ip6, 0, 16);
            s->remote_ip = 0;
            s->remote_port = 0;
            s->peer_is_v6 = 0;
            sys_ipc_reply(0, 0);
            return;
        }
        if (req.port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (net_ipv6_is_unspec(req.addr)) {
            memset(req.addr, 0, 16);
            req.addr[15] = 1U; // :: -> ::1
        }

        uint32_t mapped_v4 = 0;
        int is_v4m = net_ipv6_is_v4mapped(req.addr, &mapped_v4);
        if (is_v4m && s->v6only) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        if (is_v4m && mapped_v4 == 0U) {
            mapped_v4 = pack_ip(127, 0, 0, 1);
            net_ipv6_from_v4mapped(mapped_v4, req.addr);
        }

        if (s->type == SOCK_DGRAM) {
            memcpy(s->remote_ip6, req.addr, 16);
            s->remote_ip = is_v4m ? mapped_v4 : 0U;
            s->remote_port = req.port;
            s->peer_is_v6 = (uint8_t)(is_v4m ? 0 : 1);
            if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
            sys_ipc_reply(0, 0);
            return;
        }

        if (s->tcp_state != TCP_CLOSED) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        memcpy(s->remote_ip6, req.addr, 16);
        s->remote_port = req.port;
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        s->last_error = 0;
        s->send_buf_head = 0;
        s->send_buf_len = 0;
        s->recv_buf_head = 0;
        s->recv_buf_len = 0;
        tcpip_free_ooo_queue(s);

        uint32_t isn = 0;
        if (is_v4m) {
            s->peer_is_v6 = 0;
            s->remote_ip = mapped_v4;
            if (s->local_ip == 0) {
                s->local_ip = is_loopback_ip(mapped_v4) ? mapped_v4 : g_ip;
            }
            net_ipv6_from_v4mapped(s->local_ip, s->local_ip6);
            isn = tcpip_generate_isn(s->local_ip, s->local_port, mapped_v4, req.port);
        } else {
            s->peer_is_v6 = 1;
            s->remote_ip = 0;
            if (net_ipv6_is_unspec(s->local_ip6)) {
                tcpip_ipv6_select_src(req.addr, s->local_ip6);
            }
            isn = tcpip_generate_isn6(s->local_ip6, s->local_port, req.addr, req.port);
        }
        // Init TCP CC AFTER peer_is_v6 is set so peer_mss & IW10 use exact MSS!
        tcpip_socket_init_tcp_cc(s);
        s->retransmit_count = 0;

        uint64_t now = tcpip_uptime_ms();
        s->tcp_state = TCP_SYN_SENT;
        s->seq_num = isn + 1U;
        s->send_una_seq = s->seq_num;
        s->retransmit_time = now + TCP_RTO_INIT_MS;
        s->rtt_measuring = 1;
        s->rtt_seq = isn;
        s->rtt_time = now;

        tcpip_tcp_hash_add(s);
        tcpip_tcp_send_sock_segment_win(s, isn, 0, TCP_SYN, NULL, 0, (uint16_t)TCP_WINDOW);
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ACCEPT6: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (s->tcp_state != TCP_LISTEN || msg->buf_len < sizeof(TcpipAddr6V1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        int ready_pos = -1;
        for (int i = 0; i < s->pending_count; i++) {
            int cidx = s->pending[i];
            if (cidx >= 0 && cidx < MAX_SOCKETS && g_sockets[cidx].active
                && g_sockets[cidx].tcp_state != TCP_SYN_RECEIVED) {
                ready_pos = i;
                break;
            }
        }
        if (ready_pos < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int new_idx = s->pending[ready_pos];
        for (int i = ready_pos + 1; i < s->pending_count; i++) {
            s->pending[i - 1] = s->pending[i];
        }
        s->pending_count--;

        Socket* child = &g_sockets[new_idx];
        uint32_t tgid = msg->from_pid;
        uint32_t uid = UINT32_MAX;
        caller_identity(msg->from_pid, &tgid, &uid);
        child->parent_idx = -1;
        child->owner_tid = msg->from_pid;
        child->owner_tgid = tgid;
        child->owner_uid = uid;
        child->owners[0] = tgid;
        child->owner_count = 1;
        child->inheritable = 0;
        child->last_auth_tid = 0;
        child->last_auth_ms = 0;

        TcpipAddr6V1 peer = { 0 };
        if (child->peer_is_v6) {
            memcpy(peer.addr, child->remote_ip6, 16);
        } else {
            net_ipv6_from_v4mapped(child->remote_ip, peer.addr);
        }
        peer.port = child->remote_port;
        peer.scope_id = (child->peer_is_v6 && net_ipv6_is_link_local(peer.addr)) ? 1U : 0U;
        memcpy(ipc_buf, &peer, sizeof(peer));
        sys_ipc_reply((uint64_t)socket_encode_id(new_idx, child->generation), 0);
        break;
    }

    case TCPIP_SENDTO6: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s || s->type != SOCK_DGRAM || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len < sizeof(TcpipAddr6V1) || msg->buf_len > TCPIP_IPC_MAX_BUF) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        TcpipAddr6V1 dst;
        memcpy(&dst, ipc_buf, sizeof(dst));
        if (dst.port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        uint32_t data_len = msg->buf_len - (uint32_t)sizeof(TcpipAddr6V1);
        const uint8_t* payload = ipc_buf + sizeof(TcpipAddr6V1);
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();

        uint32_t mapped_v4 = 0;
        int rc;
        if (net_ipv6_is_v4mapped(dst.addr, &mapped_v4)) {
            if (s->v6only) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
                return;
            }
            rc = tcpip_udp_send_packet(mapped_v4, s->local_port, dst.port,
                                       payload, data_len);
        } else {
            rc = tcpip_udp6_send_packet(s->local_ip6, dst.addr,
                                        s->local_port, dst.port,
                                        payload, data_len);
        }
        if (rc < 0) {
            sys_ipc_reply((uint64_t)(int64_t)rc, 0);
            return;
        }
        sys_ipc_reply((uint64_t)data_len, 0);
        break;
    }

    case TCPIP_RECVFROM6: {
        uint64_t raw_id = msg->arg1 & 0xFFFFFFFFU;
        int peek = (int)((msg->arg1 >> 32) & 1U);
        Socket* s = socket_resolve(raw_id, msg->from_pid);
        if (!s || s->type != SOCK_DGRAM || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t req_len = msg->buf_len;
        if (req_len > TCPIP_IPC_MAX_BUF) req_len = TCPIP_IPC_MAX_BUF;
        if (req_len < sizeof(TcpipAddr6V1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->udp_head < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int slot_idx = s->udp_head;
        UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
        uint32_t max_payload = req_len - (uint32_t)sizeof(TcpipAddr6V1);
        uint32_t copy_len = pkt->len <= max_payload ? pkt->len : max_payload;
        TcpipAddr6V1 hdr = { 0 };
        memcpy(hdr.addr, pkt->src_ip6, 16);
        hdr.port = pkt->src_port;
        hdr.data_len = pkt->len;
        hdr.scope_id = (pkt->is_v6 && net_ipv6_is_link_local(pkt->src_ip6)) ? 1U : 0U;
        memcpy(ipc_buf, &hdr, sizeof(hdr));
        if (copy_len > 0) memcpy(ipc_buf + sizeof(hdr), pkt->data, copy_len);
        if (!peek) {
            s->udp_head = pkt->next;
            if (s->udp_head < 0) s->udp_tail = -1;
            s->udp_count--;
            tcpip_udp_slot_free(slot_idx);
        }
        sys_ipc_reply((uint64_t)copy_len, 0);
        break;
    }

    case TCPIP_GETSOCKNAME6: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len < sizeof(TcpipAddr6V1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        TcpipAddr6V1 out = { 0 };
        memcpy(out.addr, s->local_ip6, 16);
        out.port = s->local_port;
        out.scope_id = net_ipv6_is_link_local(out.addr) ? 1U : 0U;
        memcpy(ipc_buf, &out, sizeof(out));
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_GETPEERNAME6: {
        Socket* s = socket_resolve(msg->arg1, msg->from_pid);
        if (!s || s->family != TCPIP_AF_INET6) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len < sizeof(TcpipAddr6V1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->remote_port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        TcpipAddr6V1 out = { 0 };
        if (s->peer_is_v6) {
            memcpy(out.addr, s->remote_ip6, 16);
        } else {
            net_ipv6_from_v4mapped(s->remote_ip, out.addr);
        }
        out.port = s->remote_port;
        out.scope_id = (s->peer_is_v6 && net_ipv6_is_link_local(out.addr)) ? 1U : 0U;
        memcpy(ipc_buf, &out, sizeof(out));
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_GETADDR6: {
        if (msg->buf_len < sizeof(TcpipAddr6InfoV1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        TcpipAddr6InfoV1 info = { 0 };
        if (g_ip6_ll_valid) {
            memcpy(info.link_local, g_ip6_ll, 16);
            info.flags |= TCPIP_ADDR6_FLAG_LINK_LOCAL;
        }
        if (g_ip6_global_valid) {
            memcpy(info.global, g_ip6_global, 16);
            info.flags |= TCPIP_ADDR6_FLAG_GLOBAL;
        }
        memcpy(ipc_buf, &info, sizeof(info));
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_GETOPT: {
        Socket* s = socket_resolve(msg->arg0, msg->from_pid);
        if (!s) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        uint32_t opt = (uint32_t)msg->arg1;
        if (opt == TCPIP_OPT_REUSEADDR) {
            sys_ipc_reply((uint64_t)s->reuseaddr, 0);
        } else if (opt == TCPIP_OPT_NODELAY) {
            sys_ipc_reply((uint64_t)s->nodelay, 0);
        } else if (opt == TCPIP_OPT_IPV6_V6ONLY) {
            if (s->family != TCPIP_AF_INET6) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
                return;
            }
            sys_ipc_reply((uint64_t)s->v6only, 0);
        } else if (opt == TCPIP_OPT_ERROR) {
            // Atomically read & clear pending socket error (POSIX getsockopt(SO_ERROR)).
            int32_t err = s->last_error;
            s->last_error = 0;
            uint64_t mag = (err < 0) ? (uint64_t)(-(int64_t)err) : 0ULL;
            sys_ipc_reply(mag, 0);
        } else {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        }
        break;
    }

    default:
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        break;
    }
}
