#include "tcpipd_internal.h"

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
}

static uint32_t tcp_ooo_drain(Socket* s, int sidx) {
    uint32_t drained = 0;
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
                    progress = 1;
                    cur = next;
                    continue;
                }
                uint32_t rem_len = node->len - trim;
                uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
                uint32_t copy = rem_len <= space ? rem_len : space;
                if (copy == 0) return drained;
                memcpy(g_sock_recv_bufs[sidx] + s->recv_buf_len,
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
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM
            && s->tcp_state != TCP_LISTEN
            && s->local_port == local_port
            && s->remote_ip == remote_ip
            && s->remote_port == remote_port) {
            return s;
        }
    }
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM
            && s->tcp_state == TCP_LISTEN
            && s->local_port == local_port
            && (s->local_ip == 0 || s->local_ip == dst_ip)) {
            return s;
        }
    }
    return NULL;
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

void tcpip_tcp_send_segment_win(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                                uint16_t dst_port, uint32_t seq, uint32_t ack,
                                uint8_t flags, const uint8_t* data,
                                uint16_t data_len, uint16_t window) {
    uint8_t buf[FRAME_BUF_SIZE];
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader);
    int with_mss = ((flags & TCP_SYN) != 0 && data_len == 0);
    if (with_mss) hdr_len += 4U;
    uint32_t total = hdr_len + data_len;
    if (total > sizeof(buf) - sizeof(Ipv4Header)) return;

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
    (void)tcpip_ipv4_send(dst_ip, IP_PROTO_TCP, buf, total);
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

void tcpip_tcp_process(uint32_t src_ip, uint32_t dst_ip,
                        const uint8_t* data, uint32_t len) {
    if (len < sizeof(TcpHeader)) return;
    const TcpHeader* tcp = (const TcpHeader*)data;
    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);
    uint32_t ack = ntohl(tcp->ack_num);
    uint8_t flags = tcp->flags;

    if (flags & TCP_RST) {
        Socket* s = tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (s && s->tcp_state != TCP_LISTEN) {
            tcpip_free_ooo_queue(s);
            s->last_error = (s->tcp_state == TCP_SYN_SENT)
                ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_PEER_CLOSED;
            s->tcp_state = TCP_CLOSED;
            tcpip_notify_state();
        }
        return;
    }

    uint8_t hdr_size = (uint8_t)((tcp->data_offset >> 4) * 4U);
    if (hdr_size < sizeof(TcpHeader) || hdr_size > len) return;
    const uint8_t* payload = data + hdr_size;
    uint32_t payload_len = len - hdr_size;

    if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
        Socket* ls = tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (!ls || ls->tcp_state != TCP_LISTEN) {
            tcpip_tcp_send_rst(dst_ip, src_ip, dst_port, src_port, 0);
            return;
        }
        int idx = -1;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (!g_sockets[i].active) { idx = i; break; }
        }
        if (idx < 0 || ls->pending_count >= MAX_PENDING_CONNS) {
            tcpip_tcp_send_rst(dst_ip, src_ip, dst_port, src_port, 0);
            return;
        }
        Socket* ns = &g_sockets[idx];
        memset(ns, 0, sizeof(*ns));
        ns->active = 1;
        ns->refcount = 1;
        ns->type = SOCK_STREAM;
        ns->udp_head = -1;
        ns->udp_tail = -1;
        ns->ooo_head = -1;
        ns->local_ip = dst_ip;
        ns->local_port = dst_port;
        ns->remote_ip = src_ip;
        ns->remote_port = src_port;
        ns->tcp_state = TCP_SYN_RECEIVED;
        uint32_t isn = (uint32_t)(tcpip_uptime_ms() ^ ((uint32_t)g_my_pid << 16) ^ ((uint32_t)idx << 8));
        ns->ack_num = seq + 1U;
        tcpip_tcp_send_segment(ns->local_ip, src_ip, dst_port, src_port,
                         isn, ns->ack_num, TCP_SYN | TCP_ACK, NULL, 0);
        ns->seq_num = isn + 1U;
        ns->send_una_seq = ns->seq_num;
        ls->pending[ls->pending_count++] = idx;
        tcpip_notify_state();
        return;
    }

    Socket* s = tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
    if (!s || s->tcp_state == TCP_LISTEN) {
        if (!(flags & TCP_RST)) {
            tcpip_tcp_send_rst(dst_ip, src_ip, dst_port, src_port, (flags & TCP_ACK) ? ack : 0);
        }
        return;
    }

    switch (s->tcp_state) {
    case TCP_SYN_SENT:
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            s->ack_num = seq + 1U;
            s->send_una_seq = s->seq_num;
            s->tcp_state = TCP_ESTABLISHED;
            s->retransmit_count = 0;
            tcpip_tcp_send_segment(s->local_ip, src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
            tcpip_notify_state();
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_ESTABLISHED;
            tcpip_notify_state();
        }
        break;

    case TCP_ESTABLISHED:
    case TCP_FIN_WAIT_1:
    case TCP_FIN_WAIT_2: {
        int sidx = tcpip_socket_index(s);
        int send_ack = 0;
        int state_changed = 0;

        if ((flags & TCP_ACK) && s->send_buf_len > 0) {
            int32_t diff = (int32_t)(ack - s->send_una_seq);
            if (diff > 0 && (uint32_t)diff <= s->send_buf_len) {
                uint32_t acked = (uint32_t)diff;
                uint32_t rem = s->send_buf_len - acked;
                if (rem > 0) {
                    memmove(g_sock_send_bufs[sidx],
                            g_sock_send_bufs[sidx] + acked, rem);
                }
                s->send_buf_len = rem;
                s->send_una_seq += acked;
                s->retransmit_count = 0;
                s->retransmit_time = s->send_buf_len > 0
                    ? (tcpip_uptime_ms() + TCP_RETRANSMIT_MS) : 0;
                state_changed = 1;
            }
        }

        if (payload_len > 0) {
            int32_t behind = (int32_t)(s->ack_num - seq);
            if (behind > 0) {
                uint32_t trim = (uint32_t)behind;
                if (trim >= payload_len) {
                    payload_len = 0;
                    send_ack = 1;
                } else {
                    payload += trim;
                    payload_len -= trim;
                    seq = s->ack_num;
                }
            }
        }

        if (payload_len > 0 && seq == s->ack_num) {
            uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
            uint32_t copy = payload_len <= space ? payload_len : space;
            if (copy > 0) {
                memcpy(g_sock_recv_bufs[sidx] + s->recv_buf_len, payload, copy);
                s->recv_buf_len += copy;
                s->ack_num += copy;
                state_changed = 1;
            }
            if (tcp_ooo_drain(s, sidx) > 0) {
                state_changed = 1;
                send_ack = 1;
            }
            s->ack_pending = 1;
            s->ack_packets++;
            if (s->ack_packets >= 4U || (SOCK_BUF_CAP - s->recv_buf_len) < (TCP_WINDOW / 2U)) {
                send_ack = 1;
            }
        } else if (payload_len > 0) {
            uint32_t ahead = seq - s->ack_num;
            uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
            if ((int32_t)ahead > 0 && ahead + payload_len <= space
                && payload_len <= TCP_OOO_DATA_MAX) {
                tcp_ooo_store(s, seq, payload, (uint16_t)payload_len);
            }
            send_ack = 1;
        }

        if (flags & TCP_FIN) {
            if (seq + payload_len == s->ack_num) {
                s->ack_num++;
                send_ack = 1;
                state_changed = 1;
                if (s->tcp_state == TCP_ESTABLISHED) {
                    s->tcp_state = TCP_CLOSE_WAIT;
                } else if (s->tcp_state == TCP_FIN_WAIT_1) {
                    s->tcp_state = (flags & TCP_ACK) ? TCP_TIME_WAIT : TCP_CLOSING;
                    if (s->tcp_state == TCP_TIME_WAIT) s->retransmit_time = tcpip_uptime_ms() + 1000U;
                    else if (s->refcount == 0) s->retransmit_time = tcpip_uptime_ms() + 3000U;
                } else if (s->tcp_state == TCP_FIN_WAIT_2) {
                    s->tcp_state = TCP_TIME_WAIT;
                    s->retransmit_time = tcpip_uptime_ms() + 1000U;
                }
            } else {
                send_ack = 1;
            }
        } else if (s->tcp_state == TCP_FIN_WAIT_1 && (flags & TCP_ACK)
                   && s->send_buf_len == 0) {
            s->tcp_state = TCP_FIN_WAIT_2;
            if (s->refcount == 0) s->retransmit_time = tcpip_uptime_ms() + 3000U;
            state_changed = 1;
        }

        if (send_ack) {
            s->ack_pending = 0;
            s->ack_packets = 0;
            tcpip_tcp_send_segment_win(s->local_ip, src_ip, dst_port, src_port,
                                       s->seq_num, s->ack_num, TCP_ACK, NULL, 0,
                                       tcpip_socket_window(s));
        }
        if (state_changed) tcpip_notify_state();
        break;
    }

    case TCP_CLOSING:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
        break;

    case TCP_LAST_ACK:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
        break;

    default:
        break;
    }
}

void tcpip_tcp_flush_acks(void) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM || !s->ack_pending) continue;
        s->ack_pending = 0;
        s->ack_packets = 0;
        if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT
            || s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2) {
            tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                       s->local_port, s->remote_port,
                                       s->seq_num, s->ack_num, TCP_ACK,
                                       NULL, 0, tcpip_socket_window(s));
        }
    }
}

