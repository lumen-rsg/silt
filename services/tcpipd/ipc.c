#include "tcpipd_internal.h"

static int socket_alloc(void) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!g_sockets[i].active) return i;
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
        tcpip_free_ooo_queue(&g_sockets[victim]);
        g_sockets[victim].tcp_state = TCP_CLOSED;
        g_sockets[victim].active = 0;
        return victim;
    }
    return -1;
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
        Socket* s = &g_sockets[idx];
        memset(s, 0, sizeof(*s));
        s->active = 1;
        s->refcount = 1;
        s->type = type;
        s->udp_head = -1;
        s->udp_tail = -1;
        s->ooo_head = -1;
        s->tcp_state = (type == SOCK_STREAM) ? TCP_CLOSED : 0;
        sys_ipc_reply((uint64_t)idx, 0);
        break;
    }

    case TCPIP_BIND: {
        int idx = (int)msg->arg0;
        uint32_t ip = (uint32_t)(msg->arg1 >> 32);
        uint16_t port = (uint16_t)(msg->arg1 & 0xFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (port == 0) port = tcpip_alloc_ephemeral_port();
        Socket* s = &g_sockets[idx];
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (i == idx || !g_sockets[i].active || g_sockets[i].type != s->type
                || g_sockets[i].local_port != port) {
                continue;
            }
            if (g_sockets[i].local_ip == 0 || ip == 0 || g_sockets[i].local_ip == ip) {
                if (!s->reuseaddr || g_sockets[i].tcp_state == TCP_LISTEN) {
                    sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ALREADY_EXISTS, 0);
                    return;
                }
            }
        }
        s->local_ip = ip;
        s->local_port = port;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_LISTEN: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type != SOCK_STREAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        s->tcp_state = TCP_LISTEN;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ACCEPT: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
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
        sys_ipc_reply((uint64_t)new_idx, 0);
        break;
    }

    case TCPIP_CONNECT: {
        int idx = (int)msg->arg0;
        uint32_t dst_ip = (uint32_t)(msg->arg1 >> 32);
        uint16_t dst_port = (uint16_t)(msg->arg1 & 0xFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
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
        s->remote_ip = dst_ip;
        s->remote_port = dst_port;
        if (s->local_ip == 0) {
            s->local_ip = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
        }
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        s->last_error = 0;
        s->send_buf_len = 0;
        s->recv_buf_len = 0;
        tcpip_free_ooo_queue(s);
        s->retransmit_count = 0;
        uint32_t isn = (uint32_t)(tcpip_uptime_ms() ^ ((uint32_t)g_my_pid << 16)
                                  ^ ((uint32_t)s->local_port << 8) ^ (uint32_t)idx);
        s->tcp_state = TCP_SYN_SENT;
        tcpip_tcp_send_segment(s->local_ip, dst_ip, s->local_port, dst_port,
                         isn, 0, TCP_SYN, NULL, 0);
        s->seq_num = isn + 1U;
        s->send_una_seq = s->seq_num;
        s->retransmit_time = tcpip_uptime_ms() + TCP_RETRANSMIT_MS;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SEND: {
        int idx = (int)msg->arg1;
        uint32_t data_len = msg->buf_len;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type == SOCK_DGRAM) {
            if (s->remote_port == 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_STATE, 0);
                return;
            }
            if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
            tcpip_udp_send_packet(s->remote_ip, s->local_port, s->remote_port,
                            ipc_buf, data_len);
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
            memcpy(g_sock_send_bufs[idx] + s->send_buf_len, ipc_buf, accept);
            uint32_t off = 0;
            while (off < accept) {
                uint32_t seg = accept - off;
                if (seg > TCP_MSS) seg = TCP_MSS;
                tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                           s->local_port, s->remote_port,
                                           s->seq_num, s->ack_num, TCP_ACK | TCP_PSH,
                                           g_sock_send_bufs[idx] + s->send_buf_len + off,
                                           (uint16_t)seg, tcpip_socket_window(s));
                s->seq_num += seg;
                off += seg;
            }
            s->send_buf_len += accept;
            s->retransmit_time = tcpip_uptime_ms() + TCP_RETRANSMIT_MS;
        }
        sys_ipc_reply((uint64_t)accept, 0);
        break;
    }

    case TCPIP_RECV: {
        int idx = (int)(msg->arg1 & 0xFFFFU);
        int peek = (int)((msg->arg1 >> 16) & 1U);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type == SOCK_DGRAM) {
            if (s->udp_head < 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
                return;
            }
            int slot_idx = s->udp_head;
            UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
            uint32_t copy_len = pkt->len <= msg->buf_len ? pkt->len : msg->buf_len;
            if (copy_len > 0) memcpy(ipc_buf, pkt->data, copy_len);
            if (!peek) {
                s->udp_head = pkt->next;
                if (s->udp_head < 0) s->udp_tail = -1;
                s->udp_count--;
                pkt->used = 0;
                pkt->next = -1;
            }
            sys_ipc_reply((uint64_t)copy_len, 0);
            return;
        }
        if (s->recv_buf_len > 0) {
            uint32_t old_win = tcpip_socket_window(s);
            uint32_t copy_len = s->recv_buf_len <= msg->buf_len
                ? s->recv_buf_len : msg->buf_len;
            if (copy_len > 0) memcpy(ipc_buf, g_sock_recv_bufs[idx], copy_len);
            if (!peek && copy_len > 0) {
                uint32_t rem = s->recv_buf_len - copy_len;
                if (rem > 0) {
                    memmove(g_sock_recv_bufs[idx],
                            g_sock_recv_bufs[idx] + copy_len, rem);
                }
                s->recv_buf_len = rem;
                uint32_t new_win = tcpip_socket_window(s);
                if ((s->tcp_state == TCP_ESTABLISHED
                     || s->tcp_state == TCP_FIN_WAIT_1
                     || s->tcp_state == TCP_FIN_WAIT_2)
                    && ((old_win < (TCP_WINDOW / 2U) && new_win >= (TCP_WINDOW / 2U))
                        || (old_win < TCP_MSS && new_win >= TCP_MSS)
                        || (s->recv_buf_len == 0 && old_win < (TCP_WINDOW - TCP_MSS)))) {
                    s->ack_pending = 0;
                    s->ack_packets = 0;
                    tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                               s->local_port, s->remote_port,
                                               s->seq_num, s->ack_num, TCP_ACK,
                                               NULL, 0, tcpip_socket_window(s));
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
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->refcount > 1U) {
            s->refcount--;
            sys_ipc_reply(0, 0);
            return;
        }
        s->refcount = 0;
        tcpip_free_ooo_queue(s);
        if (s->type == SOCK_DGRAM) {
            tcpip_free_udp_queue(s);
            s->active = 0;
            tcpip_notify_state();
            sys_ipc_reply(0, 0);
            return;
        }
        if (s->tcp_state == TCP_ESTABLISHED) {
            if (!s->shut_wr) {
                tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                           s->local_port, s->remote_port,
                                           s->seq_num, s->ack_num, TCP_FIN | TCP_ACK,
                                           NULL, 0, tcpip_socket_window(s));
                s->seq_num++;
                s->shut_wr = 1;
            }
            s->tcp_state = TCP_FIN_WAIT_1;
            s->retransmit_time = tcpip_uptime_ms() + 3000U;
        } else if (s->tcp_state == TCP_CLOSE_WAIT) {
            if (!s->shut_wr) {
                tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                           s->local_port, s->remote_port,
                                           s->seq_num, s->ack_num, TCP_FIN | TCP_ACK,
                                           NULL, 0, tcpip_socket_window(s));
                s->seq_num++;
                s->shut_wr = 1;
            }
            s->tcp_state = TCP_LAST_ACK;
            s->retransmit_time = tcpip_uptime_ms() + 3000U;
        } else if (s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2
                   || s->tcp_state == TCP_CLOSING || s->tcp_state == TCP_LAST_ACK) {
            s->retransmit_time = tcpip_uptime_ms() + 3000U;
        } else if (s->tcp_state != TCP_TIME_WAIT) {
            s->tcp_state = TCP_CLOSED;
            s->active = 0;
        }
        tcpip_notify_state();
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SENDTO: {
        uint64_t packed = msg->arg1;
        int idx = (int)((packed >> 16) & 0xFFFFU);
        uint32_t dst_ip = (uint32_t)(packed >> 32);
        uint16_t dst_port = (uint16_t)(packed & 0xFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active
            || g_sockets[idx].type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->local_port == 0) s->local_port = tcpip_alloc_ephemeral_port();
        tcpip_udp_send_packet(dst_ip, s->local_port, dst_port, ipc_buf, msg->buf_len);
        sys_ipc_reply((uint64_t)msg->buf_len, 0);
        break;
    }

    case TCPIP_RECVFROM: {
        int idx = (int)(msg->arg1 & 0xFFFFU);
        int peek = (int)((msg->arg1 >> 16) & 1U);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active
            || g_sockets[idx].type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len < sizeof(NevaTcpipUdpHeaderV1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->udp_head < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int slot_idx = s->udp_head;
        UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
        uint32_t max_payload = msg->buf_len - (uint32_t)sizeof(NevaTcpipUdpHeaderV1);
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
            pkt->used = 0;
            pkt->next = -1;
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
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)TCPIP_READY_ERR, 0);
            return;
        }
        sys_ipc_reply((uint64_t)tcpip_socket_ready_mask(&g_sockets[idx]), 0);
        break;
    }

    case TCPIP_SHUTDOWN: {
        int idx = (int)msg->arg0;
        int how = (int)msg->arg1;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (how == 0 || how == 2) s->shut_rd = 1;
        if ((how == 1 || how == 2) && !s->shut_wr) {
            s->shut_wr = 1;
            if (s->type == SOCK_STREAM
                && (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)) {
                tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                           s->local_port, s->remote_port,
                                           s->seq_num, s->ack_num, TCP_FIN | TCP_ACK,
                                           NULL, 0, tcpip_socket_window(s));
                s->seq_num++;
                s->tcp_state = (s->tcp_state == TCP_ESTABLISHED)
                    ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
            }
        }
        tcpip_notify_state();
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_GETSOCKNAME: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        uint32_t ip = s->local_ip ? s->local_ip : g_ip;
        sys_ipc_reply(((uint64_t)ip << 32) | (uint64_t)s->local_port, 0);
        break;
    }

    case TCPIP_GETPEERNAME: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->remote_port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        sys_ipc_reply(((uint64_t)s->remote_ip << 32) | (uint64_t)s->remote_port, 0);
        break;
    }

    case TCPIP_GETSTATE: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        uint64_t val = ((uint64_t)(uint32_t)s->last_error << 32)
                     | (uint32_t)s->tcp_state;
        sys_ipc_reply(val, 0);
        break;
    }

    case TCPIP_GETTYPE: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        sys_ipc_reply((uint64_t)g_sockets[idx].type, 0);
        break;
    }

    case TCPIP_DUP_EVENT: {
        if (!g_state_event) {
            int64_t ev = sys_event_create(0, 64);
            if (ev <= 0 || ev > UINT32_MAX) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
                return;
            }
            g_state_event = (uint32_t)ev;
        }
        uint32_t dup = sys_handle_dup(
            g_state_event, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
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
        int idx = (int)msg->arg0;
        uint32_t opt = (uint32_t)(msg->arg1 >> 32);
        uint32_t val = (uint32_t)(msg->arg1 & 0xFFFFFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (opt == TCPIP_OPT_REUSEADDR) s->reuseaddr = val ? 1 : 0;
        else if (opt == TCPIP_OPT_NODELAY) s->nodelay = val ? 1 : 0;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ADDREF: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        g_sockets[idx].refcount++;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_RENDEZVOUS_REGISTER: {
        int64_t rc = tcpip_rendezvous_register(
            msg->arg0, msg->arg1, msg->handle);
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
        int64_t rc = tcpip_rendezvous_unregister(msg->arg0, msg->arg1);
        sys_ipc_reply((uint64_t)rc, 0);
        break;
    }

    default:
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        break;
    }
}

