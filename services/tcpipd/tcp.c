#include "tcpipd_internal.h"

static int g_tcp_hash[TCP_HASH_BUCKETS];

void tcpip_tcp_init(void) {
    for (uint32_t i = 0; i < TCP_HASH_BUCKETS; i++) {
        g_tcp_hash[i] = -1;
    }
    for (int i = 0; i < MAX_SOCKETS; i++) {
        g_sockets[i].hash_next = -1;
        g_sockets[i].parent_idx = -1;
        g_sockets[i].udp_head = -1;
        g_sockets[i].udp_tail = -1;
        g_sockets[i].ooo_head = -1;
    }
}

static uint32_t tcp_hash_bucket(uint16_t local_port, uint32_t remote_ip,
                                uint16_t remote_port) {
    uint32_t h = ((uint32_t)local_port * 2654435761U)
               ^ ((uint32_t)remote_port * 40503U)
               ^ remote_ip ^ (remote_ip >> 16);
    return h & (TCP_HASH_BUCKETS - 1U);
}

static uint32_t tcp_hash_bucket6(uint16_t local_port, const uint8_t remote_ip6[16],
                                 uint16_t remote_port) {
    uint32_t f = 0;
    for (int i = 0; i < 16; i += 4) {
        uint32_t w = ((uint32_t)remote_ip6[i] << 24)
                   | ((uint32_t)remote_ip6[i + 1] << 16)
                   | ((uint32_t)remote_ip6[i + 2] << 8)
                   | (uint32_t)remote_ip6[i + 3];
        f ^= w;
    }
    return tcp_hash_bucket(local_port, f, remote_port);
}

static uint32_t tcp_hash_bucket_sock(const Socket* s) {
    if (s->peer_is_v6) {
        return tcp_hash_bucket6(s->local_port, s->remote_ip6, s->remote_port);
    }
    return tcp_hash_bucket(s->local_port, s->remote_ip, s->remote_port);
}

void tcpip_tcp_hash_remove(Socket* s) {
    if (!s || !s->in_hash) return;
    int idx = tcpip_socket_index(s);
    uint32_t b = tcp_hash_bucket_sock(s);
    int prev = -1;
    int cur = g_tcp_hash[b];
    while (cur >= 0) {
        if (cur == idx) {
            if (prev < 0) g_tcp_hash[b] = s->hash_next;
            else g_sockets[prev].hash_next = s->hash_next;
            s->hash_next = -1;
            s->in_hash = 0;
            return;
        }
        prev = cur;
        cur = g_sockets[cur].hash_next;
    }
    // Defensive fallback in case tuple fields were modified before remove.
    for (uint32_t i = 0; i < TCP_HASH_BUCKETS; i++) {
        prev = -1;
        cur = g_tcp_hash[i];
        while (cur >= 0) {
            if (cur == idx) {
                if (prev < 0) g_tcp_hash[i] = s->hash_next;
                else g_sockets[prev].hash_next = s->hash_next;
                s->hash_next = -1;
                s->in_hash = 0;
                return;
            }
            prev = cur;
            cur = g_sockets[cur].hash_next;
        }
    }
    s->hash_next = -1;
    s->in_hash = 0;
}

void tcpip_tcp_hash_add(Socket* s) {
    if (!s) return;
    if (s->in_hash) tcpip_tcp_hash_remove(s);
    int idx = tcpip_socket_index(s);
    uint32_t b = tcp_hash_bucket_sock(s);
    s->hash_next = g_tcp_hash[b];
    g_tcp_hash[b] = idx;
    s->in_hash = 1;
}

uint32_t tcpip_generate_isn(uint32_t local_ip, uint16_t local_port,
                            uint32_t remote_ip, uint16_t remote_port) {
    uint8_t tuple[12];
    tuple[0] = (uint8_t)(local_ip >> 24);
    tuple[1] = (uint8_t)(local_ip >> 16);
    tuple[2] = (uint8_t)(local_ip >> 8);
    tuple[3] = (uint8_t)(local_ip);
    tuple[4] = (uint8_t)(remote_ip >> 24);
    tuple[5] = (uint8_t)(remote_ip >> 16);
    tuple[6] = (uint8_t)(remote_ip >> 8);
    tuple[7] = (uint8_t)(remote_ip);
    tuple[8] = (uint8_t)(local_port >> 8);
    tuple[9] = (uint8_t)(local_port);
    tuple[10] = (uint8_t)(remote_port >> 8);
    tuple[11] = (uint8_t)(remote_port);

    // RFC 6528: M (4us tick clock = 250 ticks/ms) + F(secret, 4-tuple).
    uint32_t clock_ticks = (uint32_t)(tcpip_uptime_ms() * 250ULL);
    uint64_t h = tcpip_siphash24((const uint8_t*)g_net_secret,
                                 tuple, sizeof(tuple));
    return clock_ticks + (uint32_t)(h ^ (h >> 32));
}

uint32_t tcpip_generate_isn6(const uint8_t local_ip6[16], uint16_t local_port,
                             const uint8_t remote_ip6[16], uint16_t remote_port) {
    uint8_t tuple[36];
    memcpy(tuple, local_ip6, 16);
    memcpy(tuple + 16, remote_ip6, 16);
    tuple[32] = (uint8_t)(local_port >> 8);
    tuple[33] = (uint8_t)(local_port);
    tuple[34] = (uint8_t)(remote_port >> 8);
    tuple[35] = (uint8_t)(remote_port);

    uint32_t clock_ticks = (uint32_t)(tcpip_uptime_ms() * 250ULL);
    uint64_t h = tcpip_siphash24((const uint8_t*)g_net_secret,
                                 tuple, sizeof(tuple));
    return clock_ticks + (uint32_t)(h ^ (h >> 32));
}

uint16_t tcpip_alloc_ephemeral_port(void) {
    for (uint32_t tries = 0; tries < 16384U; tries++) {
        uint16_t port = (uint16_t)g_next_port;
        g_next_port++;
        if (g_next_port > 65535U) g_next_port = 49152U;
        int used = 0;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (g_sockets[i].active && g_sockets[i].local_port == port) {
                used = 1;
                break;
            }
        }
        if (!used) return port;
    }
    return 49152U;
}

int tcpip_socket_index(const Socket* s) {
    return (int)(s - g_sockets);
}

int tcpip_ensure_send_buf(Socket* s) {
    if (!s) return -1;
    if (s->send_buf) return 0;
    void* mem = sys_mmap(NULL, SOCK_BUF_CAP, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
                         0, 0);
    if (!mem || mem == NEVA_MAP_FAILED) return -1;
    s->send_buf = (uint8_t*)mem;
    s->send_buf_head = 0;
    s->send_buf_len = 0;
    s->snd_nxt_off = 0;
    return 0;
}

int tcpip_ensure_recv_buf(Socket* s) {
    if (!s) return -1;
    if (s->recv_buf) return 0;
    void* mem = sys_mmap(NULL, SOCK_BUF_CAP, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
                         0, 0);
    if (!mem || mem == NEVA_MAP_FAILED) return -1;
    s->recv_buf = (uint8_t*)mem;
    s->recv_buf_head = 0;
    s->recv_buf_len = 0;
    return 0;
}

void tcpip_free_sock_bufs(Socket* s) {
    if (!s) return;
    if (s->send_buf) {
        (void)sys_munmap(s->send_buf, SOCK_BUF_CAP);
        s->send_buf = NULL;
    }
    if (s->recv_buf) {
        (void)sys_munmap(s->recv_buf, SOCK_BUF_CAP);
        s->recv_buf = NULL;
    }
    s->send_buf_head = 0;
    s->send_buf_len = 0;
    s->snd_nxt_off = 0;
    s->recv_buf_head = 0;
    s->recv_buf_len = 0;
}

void tcpip_free_udp_queue(Socket* s) {
    int cur = s->udp_head;
    while (cur >= 0) {
        int next = g_udp_pool[cur].next;
        g_udp_pool[cur].used = 0;
        g_udp_pool[cur].next = -1;
        cur = next;
    }
    s->udp_head = -1;
    s->udp_tail = -1;
    s->udp_count = 0;
}

void tcpip_free_ooo_queue(Socket* s) {
    int cur = s->ooo_head;
    while (cur >= 0) {
        int next = g_tcp_ooo_pool[cur].next;
        g_tcp_ooo_pool[cur].used = 0;
        g_tcp_ooo_pool[cur].next = -1;
        cur = next;
    }
    s->ooo_head = -1;
    s->ooo_count = 0;
}

void tcpip_remove_from_parent_pending(Socket* child) {
    if (!child || child->parent_idx < 0 || child->parent_idx >= MAX_SOCKETS) {
        return;
    }
    Socket* parent = &g_sockets[child->parent_idx];
    int cidx = tcpip_socket_index(child);
    if (parent->active && parent->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < parent->pending_count; i++) {
            if (parent->pending[i] == cidx) {
                for (int j = i + 1; j < parent->pending_count; j++) {
                    parent->pending[j - 1] = parent->pending[j];
                }
                parent->pending_count--;
                break;
            }
        }
    }
    child->parent_idx = -1;
}

void tcpip_socket_init_tcp_cc(Socket* s) {
    s->snd_wnd = TCP_WINDOW;
    s->cwnd = 4U * TCP_MSS;
    s->ssthresh = SOCK_BUF_CAP;
    s->srtt_ms8 = 0;
    s->rttvar_ms4 = 0;
    s->rto_ms = TCP_RTO_INIT_MS;
    s->rtt_valid = 0;
    s->rtt_measuring = 0;
    s->rtt_seq = 0;
    s->rtt_time = 0;
    s->dup_ack_count = 0;
    s->snd_nxt_off = 0;
    s->fin_pending = 0;
}

void tcpip_socket_teardown(Socket* s) {
    if (!s) return;
    tcpip_tcp_hash_remove(s);
    tcpip_remove_from_parent_pending(s);
    tcpip_free_ooo_queue(s);
    tcpip_free_udp_queue(s);
    tcpip_free_sock_bufs(s);
    tcpip_close_socket_event(s);
    s->tcp_state = TCP_CLOSED;
    s->refcount = 0;
    s->active = 0;
    s->retransmit_time = 0;
    s->syn_rcvd_deadline = 0;
}

static void tcp_rtt_update(Socket* s, uint32_t r_ms) {
    if (r_ms == 0) r_ms = 1U;
    if (r_ms > TCP_RTO_MAX_MS) r_ms = TCP_RTO_MAX_MS;
    if (!s->rtt_valid) {
        s->srtt_ms8 = r_ms << 3;
        s->rttvar_ms4 = r_ms << 1; // 4 * (R / 2) = 2 * R
        s->rtt_valid = 1;
    } else {
        uint32_t srtt = s->srtt_ms8 >> 3;
        uint32_t diff = srtt > r_ms ? (srtt - r_ms) : (r_ms - srtt);
        s->rttvar_ms4 = s->rttvar_ms4 - (s->rttvar_ms4 >> 2) + diff;
        s->srtt_ms8 = s->srtt_ms8 - (s->srtt_ms8 >> 3) + r_ms;
    }
    uint32_t k_rttvar = s->rttvar_ms4;
    if (k_rttvar < 50U) k_rttvar = 50U;
    uint32_t rto = (s->srtt_ms8 >> 3) + k_rttvar;
    if (rto < TCP_RTO_MIN_MS) rto = TCP_RTO_MIN_MS;
    if (rto > TCP_RTO_MAX_MS) rto = TCP_RTO_MAX_MS;
    s->rto_ms = rto;
}

static void tcp_ooo_store(Socket* s, uint32_t seq, const uint8_t* data, uint16_t len) {
    if (!data || len == 0 || len > TCP_OOO_DATA_MAX) return;
    int cur = s->ooo_head;
    while (cur >= 0) {
        if (g_tcp_ooo_pool[cur].seq == seq) {
            if (len > g_tcp_ooo_pool[cur].len) {
                memcpy(g_tcp_ooo_pool[cur].data, data, len);
                g_tcp_ooo_pool[cur].len = len;
            }
            return;
        }
        cur = g_tcp_ooo_pool[cur].next;
    }
    // Enforce per-socket OOO cap so one connection cannot starve the global pool (SN-NET-07).
    if (s->ooo_count >= MAX_TCP_OOO_PER_SOCKET) return;

    int slot = -1;
    for (int i = 0; i < MAX_TCP_OOO_SEGS; i++) {
        if (!g_tcp_ooo_pool[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return;
    g_tcp_ooo_pool[slot].used = 1;
    g_tcp_ooo_pool[slot].seq = seq;
    g_tcp_ooo_pool[slot].len = len;
    memcpy(g_tcp_ooo_pool[slot].data, data, len);
    g_tcp_ooo_pool[slot].next = s->ooo_head;
    s->ooo_head = slot;
    s->ooo_count++;
}

static uint32_t tcp_ooo_drain(Socket* s) {
    uint32_t drained = 0;
    if (!s->recv_buf && s->ooo_head >= 0 && tcpip_ensure_recv_buf(s) < 0) {
        return 0;
    }
    int progress = 1;
    while (progress && s->ooo_head >= 0) {
        progress = 0;
        int prev = -1;
        int cur = s->ooo_head;
        while (cur >= 0) {
            TcpOooSlot* node = &g_tcp_ooo_pool[cur];
            int next = node->next;
            int32_t rel = (int32_t)(node->seq - s->ack_num);
            if (rel <= 0) {
                uint32_t trim = (uint32_t)(s->ack_num - node->seq);
                if (trim >= node->len) {
                    if (prev < 0) s->ooo_head = next;
                    else g_tcp_ooo_pool[prev].next = next;
                    node->used = 0;
                    node->next = -1;
                    if (s->ooo_count > 0) s->ooo_count--;
                    progress = 1;
                    cur = next;
                    continue;
                }
                uint32_t rem_len = node->len - trim;
                uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
                uint32_t copy = rem_len <= space ? rem_len : space;
                if (copy == 0) return drained;
                tcpip_ring_write(s->recv_buf, s->recv_buf_head, s->recv_buf_len,
                                 node->data + trim, copy);
                s->recv_buf_len += copy;
                s->ack_num += copy;
                drained += copy;
                progress = 1;
                if (copy == rem_len) {
                    if (prev < 0) s->ooo_head = next;
                    else g_tcp_ooo_pool[prev].next = next;
                    node->used = 0;
                    node->next = -1;
                    if (s->ooo_count > 0) s->ooo_count--;
                    cur = next;
                    continue;
                }
                return drained;
            }
            prev = cur;
            cur = next;
        }
    }
    return drained;
}

static Socket* tcp_find_socket(uint32_t dst_ip, uint16_t local_port,
                               uint32_t remote_ip, uint16_t remote_port) {
    // O(1) hash lookup for connected/half-open IPv4 TCP 4-tuples (PERF-NET-06).
    uint32_t b = tcp_hash_bucket(local_port, remote_ip, remote_port);
    int cur = g_tcp_hash[b];
    while (cur >= 0) {
        Socket* s = &g_sockets[cur];
        if (s->active && s->type == SOCK_STREAM && !s->peer_is_v6
            && s->tcp_state != TCP_LISTEN
            && s->local_port == local_port
            && s->remote_ip == remote_ip
            && s->remote_port == remote_port) {
            return s;
        }
        cur = s->hash_next;
    }
    Socket* dual_fallback = NULL;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM
            || s->tcp_state != TCP_LISTEN
            || s->local_port != local_port) {
            continue;
        }
        if (s->family != TCPIP_AF_INET6) {
            if (s->local_ip == dst_ip) return s;
            if (s->local_ip == 0 && !dual_fallback) dual_fallback = s;
        } else if (!s->v6only) {
            uint32_t mapped = 0;
            if (net_ipv6_is_v4mapped(s->local_ip6, &mapped) && mapped == dst_ip) {
                return s;
            }
            if (net_ipv6_is_unspec(s->local_ip6) && !dual_fallback) {
                dual_fallback = s;
            }
        }
    }
    return dual_fallback;
}

static Socket* tcp_find_socket6(const uint8_t dst_ip6[16], uint16_t local_port,
                                const uint8_t remote_ip6[16], uint16_t remote_port) {
    uint32_t b = tcp_hash_bucket6(local_port, remote_ip6, remote_port);
    int cur = g_tcp_hash[b];
    while (cur >= 0) {
        Socket* s = &g_sockets[cur];
        if (s->active && s->type == SOCK_STREAM && s->peer_is_v6
            && s->tcp_state != TCP_LISTEN
            && s->local_port == local_port
            && s->remote_port == remote_port
            && memcmp(s->remote_ip6, remote_ip6, 16) == 0) {
            return s;
        }
        cur = s->hash_next;
    }
    Socket* wild_fallback = NULL;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM || s->family != TCPIP_AF_INET6
            || s->tcp_state != TCP_LISTEN || s->local_port != local_port) {
            continue;
        }
        if (memcmp(s->local_ip6, dst_ip6, 16) == 0) return s;
        if (net_ipv6_is_unspec(s->local_ip6) && !wild_fallback) {
            wild_fallback = s;
        }
    }
    return wild_fallback;
}

static uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip,
                              const uint8_t* tcp_hdr, uint32_t tcp_len) {
    uint32_t sum = 0;
    uint8_t pseudo[12];
    uint32_t sip = htonl(src_ip);
    uint32_t dip = htonl(dst_ip);
    pseudo[0] = (uint8_t)(sip & 0xFFU);
    pseudo[1] = (uint8_t)((sip >> 8) & 0xFFU);
    pseudo[2] = (uint8_t)((sip >> 16) & 0xFFU);
    pseudo[3] = (uint8_t)((sip >> 24) & 0xFFU);
    pseudo[4] = (uint8_t)(dip & 0xFFU);
    pseudo[5] = (uint8_t)((dip >> 8) & 0xFFU);
    pseudo[6] = (uint8_t)((dip >> 16) & 0xFFU);
    pseudo[7] = (uint8_t)((dip >> 24) & 0xFFU);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    pseudo[10] = (uint8_t)((tcp_len >> 8) & 0xFFU);
    pseudo[11] = (uint8_t)(tcp_len & 0xFFU);
    tcpip_checksum_accum(&sum, pseudo, 12);
    tcpip_checksum_accum(&sum, tcp_hdr, tcp_len);
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)~sum;
}

uint16_t tcpip_socket_window(const Socket* s) {
    if (!s || s->recv_buf_len >= SOCK_BUF_CAP) return 0U;
    uint32_t avail = SOCK_BUF_CAP - s->recv_buf_len;
    return avail > TCP_WINDOW ? (uint16_t)TCP_WINDOW : (uint16_t)avail;
}

static inline int tcp_seq_in_window(uint32_t seq, uint32_t rcv_nxt,
                                    uint32_t rcv_wnd) {
    if (rcv_wnd == 0) return seq == rcv_nxt;
    return (uint32_t)(seq - rcv_nxt) < rcv_wnd;
}

void tcpip_tcp_send_segment_win(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                                uint16_t dst_port, uint32_t seq, uint32_t ack,
                                uint8_t flags, const uint8_t* data,
                                uint16_t data_len, uint16_t window) {
    uint8_t buf[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)];
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader);
    int with_mss = ((flags & TCP_SYN) != 0 && data_len == 0);
    if (with_mss) hdr_len += 4U;
    uint32_t total = hdr_len + data_len;
    if (total > sizeof(buf)) return;

    TcpHeader* tcp = (TcpHeader*)buf;
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons(window);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (with_mss) {
        buf[sizeof(TcpHeader) + 0] = 2U;
        buf[sizeof(TcpHeader) + 1] = 4U;
        buf[sizeof(TcpHeader) + 2] = (uint8_t)(TCP_MSS >> 8);
        buf[sizeof(TcpHeader) + 3] = (uint8_t)(TCP_MSS & 0xFFU);
    }
    if (data && data_len > 0) memcpy(buf + hdr_len, data, data_len);

    uint32_t eff_src = src_ip ? src_ip : (is_loopback_ip(dst_ip) ? dst_ip : g_ip);
    tcp->checksum = htons(tcp_checksum(eff_src, dst_ip, buf, total));
    (void)tcpip_ipv4_send_from(eff_src, dst_ip, IP_PROTO_TCP, buf, total);
}

static void tcp_send_v6_segment_win(const uint8_t src_ip6[16],
                                    const uint8_t dst_ip6[16],
                                    uint16_t src_port, uint16_t dst_port,
                                    uint32_t seq, uint32_t ack, uint8_t flags,
                                    const uint8_t* data, uint16_t data_len,
                                    uint16_t window) {
    uint8_t buf[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv6Header)];
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader);
    int with_mss = ((flags & TCP_SYN) != 0 && data_len == 0);
    if (with_mss) hdr_len += 4U;
    uint32_t total = hdr_len + data_len;
    if (total > sizeof(buf)) return;

    TcpHeader* tcp = (TcpHeader*)buf;
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons(window);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (with_mss) {
        buf[sizeof(TcpHeader) + 0] = 2U;
        buf[sizeof(TcpHeader) + 1] = 4U;
        buf[sizeof(TcpHeader) + 2] = (uint8_t)(TCP_MSS_V6 >> 8);
        buf[sizeof(TcpHeader) + 3] = (uint8_t)(TCP_MSS_V6 & 0xFFU);
    }
    if (data && data_len > 0) memcpy(buf + hdr_len, data, data_len);

    uint8_t eff_src[16];
    if (src_ip6 && !net_ipv6_is_unspec(src_ip6)) {
        memcpy(eff_src, src_ip6, 16);
    } else {
        tcpip_ipv6_select_src(dst_ip6, eff_src);
    }
    tcp->checksum = htons(net_ipv6_upper_checksum(eff_src, dst_ip6, IP_PROTO_TCP,
                                                  buf, total));
    (void)tcpip_ipv6_send_from(eff_src, dst_ip6, IP_PROTO_TCP, 64, buf, total);
}

void tcpip_tcp_send_sock_segment_win(const Socket* s, uint32_t seq, uint32_t ack,
                                     uint8_t flags, const uint8_t* data,
                                     uint16_t data_len, uint16_t window) {
    if (!s) return;
    if (s->peer_is_v6) {
        tcp_send_v6_segment_win(s->local_ip6, s->remote_ip6,
                                s->local_port, s->remote_port,
                                seq, ack, flags, data, data_len, window);
    } else {
        tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                   s->local_port, s->remote_port,
                                   seq, ack, flags, data, data_len, window);
    }
}

void tcpip_tcp_send_sock_rst(const Socket* s, uint32_t seq) {
    if (!s) return;
    tcpip_tcp_send_sock_segment_win(s, seq, 0, TCP_RST, NULL, 0, (uint16_t)TCP_WINDOW);
}

static void tcp_send_ring_segment(Socket* s, uint32_t off, uint16_t seg_len,
                                  uint8_t flags) {
    uint8_t buf[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)];
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader);
    uint32_t max_payload = s->peer_is_v6
        ? (FRAME_BUF_SIZE - (uint32_t)sizeof(EthHeader) - (uint32_t)sizeof(Ipv6Header))
        : (FRAME_BUF_SIZE - (uint32_t)sizeof(EthHeader) - (uint32_t)sizeof(Ipv4Header));
    uint32_t total = hdr_len + seg_len;
    if (!s->send_buf || total > max_payload) return;

    TcpHeader* tcp = (TcpHeader*)buf;
    tcp->src_port = htons(s->local_port);
    tcp->dst_port = htons(s->remote_port);
    tcp->seq_num = htonl(s->send_una_seq + off);
    tcp->ack_num = htonl(s->ack_num);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons(tcpip_socket_window(s));
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (seg_len > 0) {
        tcpip_ring_read_at(s->send_buf, s->send_buf_head, off,
                           buf + hdr_len, seg_len);
    }
    if (s->peer_is_v6) {
        uint8_t eff_src[16];
        if (!net_ipv6_is_unspec(s->local_ip6)) {
            memcpy(eff_src, s->local_ip6, 16);
        } else {
            tcpip_ipv6_select_src(s->remote_ip6, eff_src);
        }
        tcp->checksum = htons(net_ipv6_upper_checksum(eff_src, s->remote_ip6,
                                                      IP_PROTO_TCP, buf, total));
        (void)tcpip_ipv6_send_from(eff_src, s->remote_ip6, IP_PROTO_TCP, 64, buf, total);
    } else {
        uint32_t eff_src = s->local_ip
            ? s->local_ip : (is_loopback_ip(s->remote_ip) ? s->remote_ip : g_ip);
        tcp->checksum = htons(tcp_checksum(eff_src, s->remote_ip, buf, total));
        (void)tcpip_ipv4_send_from(eff_src, s->remote_ip, IP_PROTO_TCP, buf, total);
    }
}

void tcpip_tcp_send_segment(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                             uint16_t dst_port, uint32_t seq, uint32_t ack,
                             uint8_t flags, const uint8_t* data,
                             uint16_t data_len) {
    tcpip_tcp_send_segment_win(src_ip, dst_ip, src_port, dst_port, seq, ack,
                               flags, data, data_len, (uint16_t)TCP_WINDOW);
}

void tcpip_tcp_send_rst(uint32_t src_ip, uint32_t dst_ip,
                         uint16_t src_port, uint16_t dst_port, uint32_t seq) {
    tcpip_tcp_send_segment(src_ip, dst_ip, src_port, dst_port, seq, 0, TCP_RST, NULL, 0);
}

void tcpip_tcp_send_rst_ack(uint32_t src_ip, uint32_t dst_ip,
                            uint16_t src_port, uint16_t dst_port,
                            uint32_t seq, uint32_t ack) {
    tcpip_tcp_send_segment(src_ip, dst_ip, src_port, dst_port,
                           seq, ack, TCP_RST | TCP_ACK, NULL, 0);
}

void tcpip_tcp_transmit(Socket* s) {
    if (!s || !s->active || s->type != SOCK_STREAM) return;
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT
        && s->tcp_state != TCP_FIN_WAIT_1 && s->tcp_state != TCP_LAST_ACK) {
        return;
    }

    uint64_t now = tcpip_uptime_ms();
    uint32_t eff_wnd = s->snd_wnd < s->cwnd ? s->snd_wnd : s->cwnd;
    uint32_t mss = s->peer_is_v6 ? TCP_MSS_V6 : TCP_MSS;

    while (s->send_buf && s->snd_nxt_off < s->send_buf_len
           && s->snd_nxt_off < eff_wnd) {
        uint32_t avail_data = s->send_buf_len - s->snd_nxt_off;
        uint32_t avail_wnd = eff_wnd - s->snd_nxt_off;
        uint32_t seg = avail_data < avail_wnd ? avail_data : avail_wnd;
        if (seg > mss) seg = mss;

        // Nagle algorithm when TCP_NODELAY is not set and connection is not closing.
        if (!s->nodelay && !s->fin_pending && !s->shut_wr
            && seg < mss && s->snd_nxt_off > 0
            && (s->snd_nxt_off + seg == s->send_buf_len)) {
            break;
        }

        uint8_t flags = TCP_ACK;
        if (s->snd_nxt_off + seg == s->send_buf_len) flags |= TCP_PSH;

        if (!s->rtt_measuring && s->retransmit_count == 0) {
            s->rtt_measuring = 1;
            s->rtt_seq = s->send_una_seq + s->snd_nxt_off;
            s->rtt_time = now;
        }
        tcp_send_ring_segment(s, s->snd_nxt_off, (uint16_t)seg, flags);
        s->snd_nxt_off += seg;
        s->seq_num = s->send_una_seq + s->snd_nxt_off;
    }

    if (s->fin_pending && s->snd_nxt_off == s->send_buf_len) {
        tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num,
                                        TCP_FIN | TCP_ACK, NULL, 0,
                                        tcpip_socket_window(s));
        s->seq_num++;
        s->fin_pending = 0;
        if (s->retransmit_time == 0) {
            s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
        }
    }

    if (s->send_buf_len > 0 && s->retransmit_time == 0) {
        s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
    }
}

void tcpip_tcp_retransmit_una(Socket* s) {
    if (!s || !s->active || s->type != SOCK_STREAM) return;
    if (s->send_buf && s->send_buf_len > 0) {
        uint32_t seg = s->send_buf_len;
        if (s->snd_wnd == 0 && s->snd_nxt_off == 0) {
            // Zero-window probe: send 1 byte to elicit a window update.
            seg = 1U;
            s->snd_nxt_off = 1U;
            s->seq_num = s->send_una_seq + 1U;
        } else {
            uint32_t mss = s->peer_is_v6 ? TCP_MSS_V6 : TCP_MSS;
            if (s->snd_nxt_off > 0 && seg > s->snd_nxt_off) seg = s->snd_nxt_off;
            if (seg > mss) seg = mss;
            if (s->snd_nxt_off == 0) {
                s->snd_nxt_off = seg;
                s->seq_num = s->send_una_seq + seg;
            }
        }
        tcp_send_ring_segment(s, 0, (uint16_t)seg, TCP_ACK | TCP_PSH);
    } else if ((s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_LAST_ACK)
               && !s->fin_pending) {
        tcpip_tcp_send_sock_segment_win(s, s->seq_num - 1U, s->ack_num,
                                        TCP_FIN | TCP_ACK, NULL, 0,
                                        tcpip_socket_window(s));
    }
}

uint32_t tcpip_socket_ready_mask(const Socket* s) {
    if (!s || !s->active) return TCPIP_READY_ERR;
    uint32_t mask = 0;
    if (s->type == SOCK_DGRAM) {
        if (s->udp_count > 0) mask |= TCPIP_READY_READ;
        mask |= TCPIP_READY_WRITE;
        return mask;
    }
    if (s->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < s->pending_count; i++) {
            int cidx = s->pending[i];
            if (cidx >= 0 && cidx < MAX_SOCKETS && g_sockets[cidx].active
                && g_sockets[cidx].tcp_state != TCP_SYN_RECEIVED) {
                mask |= TCPIP_READY_READ;
                break;
            }
        }
        return mask;
    }
    if (s->recv_buf_len > 0 || s->shut_rd
        || s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_LAST_ACK
        || s->tcp_state == TCP_TIME_WAIT || s->tcp_state == TCP_CLOSED) {
        mask |= TCPIP_READY_READ;
    }
    if (!s->shut_wr
        && (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)
        && s->send_buf_len < SOCK_BUF_CAP) {
        mask |= TCPIP_READY_WRITE;
    }
    if (s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_LAST_ACK
        || s->tcp_state == TCP_TIME_WAIT || s->tcp_state == TCP_CLOSED) {
        mask |= TCPIP_READY_HUP;
    }
    if (s->last_error != 0) mask |= TCPIP_READY_ERR;
    return mask;
}

static void tcp_deliver_payload(Socket* s, uint32_t seq, const uint8_t* payload,
                                uint32_t payload_len, int* send_ack,
                                int* state_changed) {
    if (payload_len > 0) {
        int32_t behind = (int32_t)(s->ack_num - seq);
        if (behind > 0) {
            uint32_t trim = (uint32_t)behind;
            if (trim >= payload_len) {
                payload_len = 0;
                *send_ack = 1;
            } else {
                payload += trim;
                payload_len -= trim;
                seq = s->ack_num;
            }
        }
    }

    if (payload_len > 0 && seq == s->ack_num) {
        if (tcpip_ensure_recv_buf(s) == 0) {
            uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
            uint32_t copy = payload_len <= space ? payload_len : space;
            if (copy > 0) {
                tcpip_ring_write(s->recv_buf, s->recv_buf_head, s->recv_buf_len,
                                 payload, copy);
                s->recv_buf_len += copy;
                s->ack_num += copy;
                *state_changed = 1;
            }
            if (tcp_ooo_drain(s) > 0) {
                *state_changed = 1;
                *send_ack = 1;
            }
            s->ack_pending = 1;
            s->ack_packets++;
            if (s->ack_packets >= 4U
                || (SOCK_BUF_CAP - s->recv_buf_len) < (TCP_WINDOW / 2U)) {
                *send_ack = 1;
            }
        } else {
            *send_ack = 1;
        }
    } else if (payload_len > 0) {
        uint32_t ahead = seq - s->ack_num;
        uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
        if ((int32_t)ahead > 0 && ahead + payload_len <= space
            && payload_len <= TCP_OOO_DATA_MAX) {
            tcp_ooo_store(s, seq, payload, (uint16_t)payload_len);
        }
        *send_ack = 1;
    }
}

static void tcp_send_raw_rst(int is_v6, uint32_t src_ip, uint32_t dst_ip,
                             const uint8_t* src_ip6, const uint8_t* dst_ip6,
                             uint16_t src_port, uint16_t dst_port,
                             uint32_t seq, uint32_t ack, uint8_t flags) {
    if (is_v6) {
        tcp_send_v6_segment_win(src_ip6, dst_ip6, src_port, dst_port,
                                seq, ack, flags, NULL, 0, (uint16_t)TCP_WINDOW);
    } else {
        tcpip_tcp_send_segment(src_ip, dst_ip, src_port, dst_port,
                               seq, ack, flags, NULL, 0);
    }
}

static void tcp_process_common(int is_v6, uint32_t src_ip, uint32_t dst_ip,
                               const uint8_t* src_ip6, const uint8_t* dst_ip6,
                               const uint8_t* data, uint32_t len) {
    const TcpHeader* tcp = (const TcpHeader*)data;
    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);
    uint32_t ack = ntohl(tcp->ack_num);
    uint8_t flags = tcp->flags;
    uint16_t peer_win = ntohs(tcp->window);

    uint8_t hdr_size = (uint8_t)((tcp->data_offset >> 4) * 4U);
    if (hdr_size < sizeof(TcpHeader) || hdr_size > len) return;
    const uint8_t* payload = data + hdr_size;
    uint32_t payload_len = len - hdr_size;

    // RFC 5961 RST validation (SN-NET-03).
    if (flags & TCP_RST) {
        Socket* s = is_v6
            ? tcp_find_socket6(dst_ip6, dst_port, src_ip6, src_port)
            : tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (!s || s->tcp_state == TCP_LISTEN) return;
        if (s->tcp_state == TCP_SYN_SENT) {
            if (!(flags & TCP_ACK) || ack != s->seq_num) return;
            tcpip_free_ooo_queue(s);
            tcpip_tcp_hash_remove(s);
            s->last_error = NEVA_STATUS_ACCESS_DENIED;
            s->tcp_state = TCP_CLOSED;
            s->retransmit_time = 0;
            tcpip_notify_socket(s);
            if (s->refcount == 0) tcpip_socket_teardown(s);
            return;
        }
        uint32_t rcv_wnd = tcpip_socket_window(s);
        if (!tcp_seq_in_window(seq, s->ack_num, rcv_wnd)) {
            return;
        }
        if (seq != s->ack_num) {
            tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                            NULL, 0, tcpip_socket_window(s));
            return;
        }
        tcpip_free_ooo_queue(s);
        tcpip_tcp_hash_remove(s);
        s->last_error = NEVA_STATUS_PEER_CLOSED;
        s->tcp_state = TCP_CLOSED;
        s->retransmit_time = 0;
        s->syn_rcvd_deadline = 0;
        tcpip_notify_socket(s);
        if (s->refcount == 0) tcpip_socket_teardown(s);
        return;
    }

    if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
        Socket* ls = is_v6
            ? tcp_find_socket6(dst_ip6, dst_port, src_ip6, src_port)
            : tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (ls && ls->tcp_state == TCP_SYN_RECEIVED && seq == ls->ack_num - 1U) {
            tcpip_tcp_send_sock_segment_win(ls, ls->seq_num - 1U, ls->ack_num,
                                            TCP_SYN | TCP_ACK, NULL, 0,
                                            (uint16_t)TCP_WINDOW);
            return;
        }
        if (!ls || ls->tcp_state != TCP_LISTEN) {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, 0, seq + payload_len + 1U,
                             TCP_RST | TCP_ACK);
            return;
        }
        int idx = -1;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (!g_sockets[i].active) { idx = i; break; }
        }
        if (idx < 0 || ls->pending_count >= MAX_PENDING_CONNS) {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, 0, seq + payload_len + 1U,
                             TCP_RST | TCP_ACK);
            return;
        }

        uint8_t next_gen = g_slot_gen[idx] == 255U ? 1U : (uint8_t)(g_slot_gen[idx] + 1U);
        g_slot_gen[idx] = next_gen;

        Socket* ns = &g_sockets[idx];
        memset(ns, 0, sizeof(*ns));
        ns->active = 1;
        ns->refcount = 1;
        ns->generation = next_gen;
        ns->type = SOCK_STREAM;
        ns->family = ls->family;
        ns->v6only = ls->v6only;
        ns->peer_is_v6 = (uint8_t)(is_v6 ? 1 : 0);
        ns->owner_tid = ls->owner_tid;
        ns->owner_tgid = ls->owner_tgid;
        ns->owner_uid = ls->owner_uid;
        ns->owners[0] = ls->owner_tgid;
        ns->owner_count = ls->owner_tgid ? 1 : 0;
        ns->parent_idx = tcpip_socket_index(ls);
        ns->hash_next = -1;
        ns->udp_head = -1;
        ns->udp_tail = -1;
        ns->ooo_head = -1;
        ns->local_port = dst_port;
        ns->remote_port = src_port;
        if (is_v6) {
            memcpy(ns->local_ip6, dst_ip6, 16);
            memcpy(ns->remote_ip6, src_ip6, 16);
        } else {
            ns->local_ip = dst_ip;
            ns->remote_ip = src_ip;
            net_ipv6_from_v4mapped(dst_ip, ns->local_ip6);
            net_ipv6_from_v4mapped(src_ip, ns->remote_ip6);
        }
        ns->tcp_state = TCP_SYN_RECEIVED;
        tcpip_socket_init_tcp_cc(ns);
        ns->snd_wnd = peer_win;

        uint32_t isn = is_v6
            ? tcpip_generate_isn6(dst_ip6, dst_port, src_ip6, src_port)
            : tcpip_generate_isn(dst_ip, dst_port, src_ip, src_port);
        uint64_t now = tcpip_uptime_ms();
        ns->ack_num = seq + 1U;
        ns->seq_num = isn + 1U;
        ns->send_una_seq = ns->seq_num;
        ns->retransmit_count = 0;
        ns->retransmit_time = now + TCP_RTO_INIT_MS;
        ns->syn_rcvd_deadline = now + TCP_SYN_RCVD_TIMEOUT_MS;
        ns->rtt_measuring = 1;
        ns->rtt_seq = isn;
        ns->rtt_time = now;

        tcpip_tcp_hash_add(ns);
        tcpip_tcp_send_sock_segment_win(ns, isn, ns->ack_num,
                                        TCP_SYN | TCP_ACK, NULL, 0,
                                        (uint16_t)TCP_WINDOW);
        ls->pending[ls->pending_count++] = idx;
        return;
    }

    Socket* s = is_v6
        ? tcp_find_socket6(dst_ip6, dst_port, src_ip6, src_port)
        : tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
    if (!s || s->tcp_state == TCP_LISTEN) {
        if (flags & TCP_ACK) {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, ack, 0, TCP_RST);
        } else {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, 0,
                             seq + payload_len + ((flags & TCP_FIN) ? 1U : 0U),
                             TCP_RST | TCP_ACK);
        }
        return;
    }

    switch (s->tcp_state) {
    case TCP_SYN_SENT:
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            if (ack != s->seq_num) {
                tcpip_tcp_send_sock_rst(s, ack);
                return;
            }
            if (s->rtt_measuring && s->retransmit_count == 0) {
                uint64_t now = tcpip_uptime_ms();
                tcp_rtt_update(s, now >= s->rtt_time ? (uint32_t)(now - s->rtt_time) : 1U);
                s->rtt_measuring = 0;
            }
            s->ack_num = seq + 1U;
            s->send_una_seq = s->seq_num;
            s->snd_wnd = peer_win;
            s->tcp_state = TCP_ESTABLISHED;
            s->retransmit_count = 0;
            s->retransmit_time = 0;
            tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                            NULL, 0, tcpip_socket_window(s));
            tcpip_notify_socket(s);
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_ACK) {
            if (ack != s->seq_num) {
                tcpip_tcp_send_sock_rst(s, ack);
                return;
            }
            if (!tcp_seq_in_window(seq, s->ack_num, tcpip_socket_window(s) + 1U)) {
                tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                                NULL, 0, tcpip_socket_window(s));
                return;
            }
            if (s->rtt_measuring && s->retransmit_count == 0) {
                uint64_t now = tcpip_uptime_ms();
                tcp_rtt_update(s, now >= s->rtt_time ? (uint32_t)(now - s->rtt_time) : 1U);
                s->rtt_measuring = 0;
            }
            s->snd_wnd = peer_win;
            s->tcp_state = TCP_ESTABLISHED;
            s->retransmit_count = 0;
            s->retransmit_time = 0;
            s->syn_rcvd_deadline = 0;
            if (payload_len > 0 || (flags & TCP_FIN)) {
                int send_ack = 0;
                int state_changed = 0;
                if (payload_len > 0) {
                    tcp_deliver_payload(s, seq, payload, payload_len,
                                        &send_ack, &state_changed);
                }
                if ((flags & TCP_FIN) && seq + payload_len == s->ack_num) {
                    s->ack_num++;
                    s->tcp_state = TCP_CLOSE_WAIT;
                    send_ack = 1;
                }
                if (send_ack) {
                    s->ack_pending = 0;
                    s->ack_packets = 0;
                    tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                                    NULL, 0, tcpip_socket_window(s));
                }
            }
            tcpip_notify_socket(s);
        }
        break;

    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:
    case TCP_FIN_WAIT_1:
    case TCP_FIN_WAIT_2: {
        int send_ack = 0;
        int state_changed = 0;
        uint64_t now = tcpip_uptime_ms();

        if (flags & TCP_ACK) {
            uint32_t old_wnd = s->snd_wnd;
            s->snd_wnd = peer_win;

            if (s->send_buf_len > 0) {
                uint32_t fin_extra = (!s->fin_pending
                                      && (s->tcp_state == TCP_FIN_WAIT_1
                                          || s->tcp_state == TCP_LAST_ACK))
                    ? 1U : 0U;
                int32_t diff = (int32_t)(ack - s->send_una_seq);
                if (diff > 0 && (uint32_t)diff <= s->snd_nxt_off + fin_extra) {
                    uint32_t total_acked = (uint32_t)diff;
                    uint32_t acked = total_acked > s->snd_nxt_off
                        ? s->snd_nxt_off : total_acked;
                    if (s->rtt_measuring && s->retransmit_count == 0
                        && (int32_t)(ack - s->rtt_seq) > 0) {
                        uint32_t r = now >= s->rtt_time
                            ? (uint32_t)(now - s->rtt_time) : 1U;
                        tcp_rtt_update(s, r);
                        s->rtt_measuring = 0;
                    }
                    s->send_buf_head = (s->send_buf_head + acked) & SOCK_BUF_MASK;
                    s->send_buf_len -= acked;
                    s->send_una_seq += total_acked;
                    s->snd_nxt_off -= acked;
                    s->retransmit_count = 0;

                    if (s->dup_ack_count >= 3U) {
                        s->cwnd = s->ssthresh;
                    } else if (s->cwnd < s->ssthresh) {
                        uint32_t inc = acked < TCP_MSS ? acked : TCP_MSS;
                        s->cwnd += inc;
                    } else {
                        uint32_t inc = (TCP_MSS * TCP_MSS) / (s->cwnd ? s->cwnd : TCP_MSS);
                        if (inc == 0) inc = 1U;
                        s->cwnd += inc;
                    }
                    if (s->cwnd > SOCK_BUF_CAP) s->cwnd = SOCK_BUF_CAP;
                    s->dup_ack_count = 0;

                    s->retransmit_time = s->send_buf_len > 0
                        ? (now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS)) : 0;
                    state_changed = 1;

                    if (s->send_buf_len == 0 && s->refcount == 0 && s->send_buf) {
                        (void)sys_munmap(s->send_buf, SOCK_BUF_CAP);
                        s->send_buf = NULL;
                        s->send_buf_head = 0;
                    }

                    tcpip_tcp_transmit(s);
                } else if (diff == 0 && payload_len == 0
                           && !(flags & (TCP_SYN | TCP_FIN))
                           && s->snd_nxt_off > 0 && peer_win == old_wnd) {
                    if (s->dup_ack_count < 255U) s->dup_ack_count++;
                    if (s->dup_ack_count == 3U) {
                        uint32_t half = s->snd_nxt_off / 2U;
                        s->ssthresh = half > (2U * TCP_MSS) ? half : (2U * TCP_MSS);
                        s->cwnd = s->ssthresh + 3U * TCP_MSS;
                        if (s->cwnd > SOCK_BUF_CAP) s->cwnd = SOCK_BUF_CAP;
                        s->rtt_measuring = 0;
                        tcpip_tcp_retransmit_una(s);
                        s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
                    } else if (s->dup_ack_count > 3U) {
                        s->cwnd += TCP_MSS;
                        if (s->cwnd > SOCK_BUF_CAP) s->cwnd = SOCK_BUF_CAP;
                        tcpip_tcp_transmit(s);
                    }
                } else if (diff == 0 && peer_win > old_wnd
                           && s->send_buf_len > s->snd_nxt_off) {
                    tcpip_tcp_transmit(s);
                }
            }
        }

        if (s->tcp_state != TCP_CLOSE_WAIT) {
            tcp_deliver_payload(s, seq, payload, payload_len,
                                &send_ack, &state_changed);
        }

        if ((flags & TCP_FIN) && s->tcp_state != TCP_CLOSE_WAIT) {
            if (seq + payload_len == s->ack_num) {
                s->ack_num++;
                send_ack = 1;
                state_changed = 1;
                if (s->tcp_state == TCP_ESTABLISHED) {
                    s->tcp_state = TCP_CLOSE_WAIT;
                } else if (s->tcp_state == TCP_FIN_WAIT_1) {
                    int fin_acked = ((flags & TCP_ACK) != 0 && !s->fin_pending
                                     && s->send_buf_len == 0 && ack == s->seq_num);
                    s->tcp_state = fin_acked ? TCP_TIME_WAIT : TCP_CLOSING;
                    if (s->tcp_state == TCP_TIME_WAIT) {
                        s->retransmit_time = now + 1000U;
                    } else if (s->refcount == 0) {
                        s->retransmit_time = now + 3000U;
                    }
                } else if (s->tcp_state == TCP_FIN_WAIT_2) {
                    s->tcp_state = TCP_TIME_WAIT;
                    s->retransmit_time = now + 1000U;
                }
            } else {
                send_ack = 1;
            }
        } else if (s->tcp_state == TCP_FIN_WAIT_1 && (flags & TCP_ACK)
                   && !s->fin_pending && s->send_buf_len == 0
                   && ack == s->seq_num) {
            s->tcp_state = TCP_FIN_WAIT_2;
            s->retransmit_count = 0;
            s->retransmit_time = (s->refcount == 0) ? (now + 3000U) : 0;
            state_changed = 1;
        }

        if (send_ack) {
            s->ack_pending = 0;
            s->ack_packets = 0;
            tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                            NULL, 0, tcpip_socket_window(s));
        }
        if (state_changed) tcpip_notify_socket(s);
        break;
    }

    case TCP_CLOSING:
        if ((flags & TCP_ACK) && ack == s->seq_num
            && tcp_seq_in_window(seq, s->ack_num, tcpip_socket_window(s) + 1U)) {
            s->tcp_state = TCP_CLOSED;
            tcpip_notify_socket(s);
            if (s->refcount == 0) tcpip_socket_teardown(s);
        }
        break;

    case TCP_LAST_ACK:
        if ((flags & TCP_ACK) && s->send_buf_len > 0) {
            uint32_t fin_extra = s->fin_pending ? 0U : 1U;
            int32_t diff = (int32_t)(ack - s->send_una_seq);
            if (diff > 0 && (uint32_t)diff <= s->snd_nxt_off + fin_extra) {
                uint32_t total_acked = (uint32_t)diff;
                uint32_t acked = total_acked > s->snd_nxt_off
                    ? s->snd_nxt_off : total_acked;
                s->send_buf_head = (s->send_buf_head + acked) & SOCK_BUF_MASK;
                s->send_buf_len -= acked;
                s->send_una_seq += total_acked;
                s->snd_nxt_off -= acked;
                s->snd_wnd = peer_win;
                s->retransmit_count = 0;
                tcpip_tcp_transmit(s);
            }
        }
        if ((flags & TCP_ACK) && !s->fin_pending && s->send_buf_len == 0
            && ack == s->seq_num
            && tcp_seq_in_window(seq, s->ack_num, tcpip_socket_window(s) + 1U)) {
            s->tcp_state = TCP_CLOSED;
            tcpip_notify_socket(s);
            if (s->refcount == 0) tcpip_socket_teardown(s);
        }
        break;

    case TCP_TIME_WAIT:
        if ((flags & TCP_FIN)
            && tcp_seq_in_window(seq, s->ack_num - 1U, tcpip_socket_window(s) + 2U)) {
            tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                            NULL, 0, tcpip_socket_window(s));
        }
        break;

    default:
        break;
    }
}

void tcpip_tcp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len) {
    if (!data || len < sizeof(TcpHeader)) return;
    // Verify inbound TCPv4 pseudo-header checksum before dispatch (SN-NET-02).
    if (tcp_checksum(src_ip, dst_ip, data, len) != 0) return;
    tcp_process_common(0, src_ip, dst_ip, NULL, NULL, data, len);
}

void tcpip_tcp6_process(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        const uint8_t* data, uint32_t len) {
    if (!src_ip6 || !dst_ip6 || !data || len < sizeof(TcpHeader)) return;
    // Verify inbound TCPv6 pseudo-header checksum before dispatch (SN-NET-02).
    if (net_ipv6_upper_checksum(src_ip6, dst_ip6, IP_PROTO_TCP, data, len) != 0) {
        return;
    }
    tcp_process_common(1, 0, 0, src_ip6, dst_ip6, data, len);
}

void tcpip_tcp_flush_acks(void) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM || !s->ack_pending) continue;
        s->ack_pending = 0;
        s->ack_packets = 0;
        if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT
            || s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2) {
            tcpip_tcp_send_sock_segment_win(s, s->seq_num, s->ack_num, TCP_ACK,
                                            NULL, 0, tcpip_socket_window(s));
        }
    }
}
