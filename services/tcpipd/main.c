#include "tcpipd_internal.h"

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return control != 0 && result.status == NEVA_STATUS_OK;
}

uint8_t  g_mac[ETH_ADDR_LEN];
uint32_t g_ip;
uint32_t g_gateway_ip;
uint32_t g_subnet_mask;
uint32_t g_dns_ip;
uint32_t g_next_port = 49152;
int      g_net_ready = 0;

Socket        g_sockets[MAX_SOCKETS];
uint8_t       g_slot_gen[MAX_SOCKETS];
UdpPacketSlot g_udp_pool[MAX_UDP_PACKETS];
TcpOooSlot    g_tcp_ooo_pool[MAX_TCP_OOO_SEGS];

ArpEntry      g_arp_cache[ARP_CACHE_SIZE];
ArpPendingPkt g_arp_pending[ARP_PENDING_PKTS];
uint32_t      g_arp_pending_ip;
uint64_t      g_arp_pending_time;
int           g_arp_pending_count;

LoopbackPkt   g_lo_queue[LO_QUEUE_CAP];
uint32_t      g_lo_head = 0;
uint32_t      g_lo_count = 0;

int      g_dhcp_state;
uint32_t g_dhcp_xid;
int      g_dhcp_retries;
uint64_t g_dhcp_retry_time;

uint32_t g_system_h;
uint32_t g_net_h;
uint32_t g_net_ring_h;
uint32_t g_net_event_h;
NevaPacketRingHeaderV1* g_net_ring;
uint32_t g_net_packet_id = 1;
uint32_t g_my_pid;
uint32_t g_state_event = 0;
uint16_t g_ip_id = 1;
uint64_t g_net_secret[2];
uint64_t g_now_ms = 0;

uint64_t g_active_sock_mask[SOCK_MASK_WORDS];
uint64_t g_ack_pending_mask[SOCK_MASK_WORDS];
uint64_t g_tx_stalled_mask[SOCK_MASK_WORDS];

static uint32_t g_endpoint;
static int      g_activation_ready;
static uint32_t g_act_tid;
static uint32_t g_rx_tid;
static uint32_t g_timer_tid;
static uint32_t g_timer_wake_event;
static uint32_t g_main_sleeping;
static uint32_t g_next_timer_seq;
static uint32_t g_next_timer_lo = UINT32_MAX;
static uint32_t g_next_timer_hi = UINT32_MAX;
static uint64_t g_prev_timer_ms = UINT64_MAX;
static uint64_t g_last_timer_run_ms = 0;
static uint8_t  g_act_stack[16384] __attribute__((aligned(16)));
static uint8_t  g_rx_stack[16384] __attribute__((aligned(16)));
static uint8_t  g_timer_stack[16384] __attribute__((aligned(16)));

static void activation_thread(uint64_t arg) {
    (void)arg;
    uint32_t act = neva_activation_bind();
    __atomic_store_n(&g_activation_ready, act ? 1 : -1, __ATOMIC_RELEASE);
    if (!act) sys_thread_exit(1, 0, 0);
    while (1) {
        NevaServiceInvocation inv = sys_service_recv(act, NEVA_DEADLINE_INFINITE);
        if (inv.status != NEVA_STATUS_OK) continue;
        if (inv.method != SERVICE_ACTIVATION_RPC_RESOLVE) {
            (void)sys_service_reply(
                act, inv.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            continue;
        }
        // Dedicated least-privilege tcpip.sshd remote (object_id == 22)
        // authorizes its resolving process to bind TCP port 22 only while
        // keeping SN-NET-01 enforced on the public tcpip.service endpoint.
        if (inv.object_id == TCPIP_OBJECT_ID_SSHD && inv.caller_pid != 0) {
            (void)sys_ipc_call(g_endpoint, TCPIP_INTERNAL_GRANT_PORT22,
                               (uint64_t)inv.caller_pid, 0, 0);
        }
        uint32_t duplicate = sys_handle_dup(
            g_endpoint, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!duplicate) {
            (void)sys_service_reply(
                act, inv.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            continue;
        }
        NevaStatus st = sys_service_reply(
            act, inv.invocation, NEVA_STATUS_OK, duplicate);
        if (st != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
    }
}

static void rx_wake_thread(uint64_t arg) {
    (void)arg;
    while (1) {
        if (sys_event_wait(g_net_event_h, NEVA_DEADLINE_INFINITE, 0)
            == NEVA_STATUS_OK) {
            // Drain any extra batched tokens from multi-packet RX deliveries.
            while (sys_event_wait(g_net_event_h, 0, EVENT_WAIT_NONBLOCK)
                   == NEVA_STATUS_OK) {
            }
            // Dekker fence paired with main(): only post RX wake IPC when frames
            // are genuinely pending AND main() is sleeping (eliminates echo loop, SILT-C15).
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (tcpip_net_rx_has_pending()
                && __atomic_load_n(&g_main_sleeping, __ATOMIC_ACQUIRE) != 0U) {
                (void)sys_ipc_call(g_endpoint, TCPIP_INTERNAL_RX_WAKE, 0, 0, 0);
            }
        }
    }
}

static uint64_t load_next_timer_ms(void) {
    while (1) {
        uint32_t s1 = __atomic_load_n(&g_next_timer_seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1U) != 0U) {
            sys_yield();
            continue;
        }
        uint32_t lo = __atomic_load_n(&g_next_timer_lo, __ATOMIC_RELAXED);
        uint32_t hi = __atomic_load_n(&g_next_timer_hi, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&g_next_timer_seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            return ((uint64_t)hi << 32) | (uint64_t)lo;
        }
    }
}

// Event-driven deadline-aware timer wakeup thread (PERF-NET-05 / PERF-TCPIP-10).
static void timer_wake_thread(uint64_t arg) {
    (void)arg;
    while (1) {
        uint64_t next_ms = load_next_timer_ms();
        uint64_t deadline_ns = NEVA_DEADLINE_INFINITE;
        if (next_ms != UINT64_MAX) {
            deadline_ns = (next_ms <= (UINT64_MAX / 1000000ULL))
                ? (next_ms * 1000000ULL) : NEVA_DEADLINE_INFINITE;
        }
        NevaStatus st = sys_event_wait(g_timer_wake_event, deadline_ns, 0);
        if (st == NEVA_STATUS_TIMED_OUT) {
            // Re-check live target before sending IPC so moved-later deadlines
            // do not cause spurious wakeups.
            uint64_t latest_ms = load_next_timer_ms();
            if (latest_ms == UINT64_MAX) continue;
            uint64_t cur_ms = g_system_h
                ? sys_rpc(g_system_h, SYSTEM_RPC_UPTIME, 0, 0) : latest_ms;
            if (cur_ms < latest_ms) continue;
            (void)sys_ipc_call(g_endpoint, TCPIP_INTERNAL_TIMER_WAKE, 0, 0, 0);
        }
    }
}

static void consider_deadline(uint64_t* earliest, uint64_t candidate) {
    if (candidate > 0 && candidate < *earliest) {
        *earliest = candidate;
    }
}

static void update_next_timer_deadline(void) {
    uint64_t earliest = UINT64_MAX;
    if (g_net_ready && g_arp_pending_ip != 0) {
        consider_deadline(&earliest, g_arp_pending_time);
    }
    if (g_net_ready && g_ndp_pending_active) {
        consider_deadline(&earliest, g_ndp_pending_time);
    }
    if (g_net_ready && g_ip6_global_valid && g_ip6_global_expire_ms > 0) {
        consider_deadline(&earliest, g_ip6_global_expire_ms);
    }
    if (g_net_ready && g_dhcp_state != DHCP_STATE_INIT) {
        if (g_dhcp_state == DHCP_STATE_SELECTING || g_dhcp_state == DHCP_STATE_REQUESTING) {
            consider_deadline(&earliest, g_dhcp_retry_time);
        } else if (g_dhcp_state == DHCP_STATE_BOUND) {
            consider_deadline(&earliest, g_dhcp_t1_time);
        } else if (g_dhcp_state == DHCP_STATE_RENEWING) {
            consider_deadline(&earliest, g_dhcp_retry_time);
            consider_deadline(&earliest, g_dhcp_t2_time);
        } else if (g_dhcp_state == DHCP_STATE_REBINDING) {
            consider_deadline(&earliest, g_dhcp_retry_time);
            consider_deadline(&earliest, g_dhcp_expire_time);
        }
    }
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            const Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_STREAM) continue;
            if (s->ack_pending && s->ack_deadline > 0) {
                consider_deadline(&earliest, s->ack_deadline);
            }
            if (s->linger_deadline > 0) {
                consider_deadline(&earliest, s->linger_deadline);
            }
            if (s->persist_active && s->persist_time > 0) {
                consider_deadline(&earliest, s->persist_time);
            }
            if (s->tcp_state == TCP_SYN_SENT) {
                consider_deadline(&earliest, s->retransmit_time);
            } else if (s->tcp_state == TCP_SYN_RECEIVED) {
                consider_deadline(&earliest, s->retransmit_time);
                consider_deadline(&earliest, s->syn_rcvd_deadline);
            } else if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT) {
                if (!s->persist_active && s->send_buf_len > 0) {
                    consider_deadline(&earliest, s->retransmit_time);
                }
            } else if (s->tcp_state == TCP_TIME_WAIT
                       || s->tcp_state == TCP_FIN_WAIT_1
                       || s->tcp_state == TCP_FIN_WAIT_2
                       || s->tcp_state == TCP_CLOSING
                       || s->tcp_state == TCP_LAST_ACK) {
                if (!s->persist_active) {
                    consider_deadline(&earliest, s->retransmit_time);
                }
            }
        }
    }
    uint64_t prev = g_prev_timer_ms;
    if (earliest != prev) {
        uint32_t seq = g_next_timer_seq;
        __atomic_store_n(&g_next_timer_seq, seq + 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&g_next_timer_lo,
                         (uint32_t)(earliest & 0xFFFFFFFFULL), __ATOMIC_RELAXED);
        __atomic_store_n(&g_next_timer_hi,
                         (uint32_t)(earliest >> 32), __ATOMIC_RELAXED);
        __atomic_store_n(&g_next_timer_seq, seq + 2U, __ATOMIC_RELEASE);
        g_prev_timer_ms = earliest;
        if (g_timer_wake_event && earliest < prev) {
            (void)sys_event_signal(g_timer_wake_event, 1);
        }
    }
}

static int spawn_helper_thread(void (*entry)(uint64_t), uint8_t* stack,
                               size_t stack_size, uint32_t* tid_out) {
    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .entry = (uint64_t)(uintptr_t)entry,
        .stack = (uint64_t)(uintptr_t)(stack + stack_size),
        .parent_tid_va = (uint64_t)(uintptr_t)tid_out,
    };
    int64_t tid = sys_thread_create(&req);
    if (tid <= 0) return -1;
    if (tid_out) __atomic_store_n(tid_out, (uint32_t)tid, __ATOMIC_RELEASE);
    return 0;
}

static void process_frame(const uint8_t* frame, uint32_t len) {
    NetPacketView packet;
    if (net_packet_parse(frame, len, &packet) < 0) return;
    switch (packet.ethertype) {
    case ETH_TYPE_ARP:
        tcpip_arp_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    case ETH_TYPE_IPV4:
        // Route all IPv4 traffic (including DHCP) through IPv4 + UDP checksum & martian checks.
        tcpip_ipv4_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    case ETH_TYPE_IPV6:
        tcpip_ipv6_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    default:
        break;
    }
}

static int drain_packets(void) {
    if (!g_net_ready || !tcpip_net_rx_has_pending()) return 0;
    int processed = 0;
    int was_full = 0;
    uint32_t budget = 64U;
    while (budget > 0) {
        const uint8_t* frame = NULL;
        uint32_t len = 0;
        int rc = tcpip_net_rx_peek(&frame, &len, &was_full);
        if (rc <= 0) break;
        process_frame(frame, len);
        tcpip_net_rx_release();
        processed = 1;
        budget--;
    }
    // If RX ring hit full depth, kick driver once after draining to re-arm RX polling.
    if (was_full) {
        (void)tcpip_net_kick_rx_recovery();
    }
    return processed;
}

static void process_timers(void) {
    uint64_t now = tcpip_uptime_ms();
    g_last_timer_run_ms = now;

    if (g_net_ready && g_arp_pending_ip != 0 && now >= g_arp_pending_time) {
        if (g_arp_pending_count < 3) {
            g_arp_pending_count++;
            g_arp_pending_time = now + 200U;
            tcpip_arp_send_request(g_arp_pending_ip);
        } else {
            tcpip_arp_clear_pending_for(g_arp_pending_ip);
            g_arp_pending_ip = 0;
            g_arp_pending_count = 0;
        }
    }

    tcpip_dhcp_timer_tick(now);
    tcpip_ndp_timer_tick(now);
    tcpip_tcp_flush_acks(now, 0);

    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_STREAM) continue;

            if (s->tcp_state == TCP_SYN_SENT && s->retransmit_time > 0
                && now >= s->retransmit_time) {
                if (s->retransmit_count < TCP_MAX_RETRIES) {
                    s->rtt_measuring = 0;
                    tcpip_tcp_send_sock_segment_win(s, s->seq_num - 1U, 0, TCP_SYN,
                                                    NULL, 0, (uint16_t)TCP_WINDOW);
                    s->retransmit_count++;
                    uint32_t next_rto = s->rto_ms ? (s->rto_ms * 2U) : (TCP_RTO_INIT_MS * 2U);
                    if (next_rto > TCP_RTO_MAX_MS) next_rto = TCP_RTO_MAX_MS;
                    s->rto_ms = next_rto;
                    s->retransmit_time = now + next_rto;
                } else {
                    s->last_error = NEVA_STATUS_TIMED_OUT;
                    tcpip_tcp_hash_remove(s);
                    s->tcp_state = TCP_CLOSED;
                    s->retransmit_time = 0;
                    if (s->refcount == 0) {
                        tcpip_notify_socket_now(s);
                        tcpip_socket_teardown(s);
                    } else {
                        tcpip_notify_socket(s);
                    }
                }
                continue;
            }

            // SN-NET-04: TCP_SYN_RECEIVED retransmission + hard expiration timeout.
            if (s->tcp_state == TCP_SYN_RECEIVED) {
                if ((s->syn_rcvd_deadline > 0 && now >= s->syn_rcvd_deadline)
                    || s->retransmit_count >= TCP_MAX_RETRIES) {
                    tcpip_socket_teardown(s);
                    continue;
                }
                if (s->retransmit_time > 0 && now >= s->retransmit_time) {
                    s->rtt_measuring = 0;
                    tcpip_tcp_send_sock_segment_win(s, s->seq_num - 1U, s->ack_num,
                                                    TCP_SYN | TCP_ACK, NULL, 0,
                                                    (uint16_t)TCP_WINDOW);
                    s->retransmit_count++;
                    uint32_t next_rto = s->rto_ms ? (s->rto_ms * 2U) : (TCP_RTO_INIT_MS * 2U);
                    if (next_rto > TCP_RTO_MAX_MS) next_rto = TCP_RTO_MAX_MS;
                    s->rto_ms = next_rto;
                    s->retransmit_time = now + next_rto;
                }
                continue;
            }

            // Hard linger expiration for closed (refcount == 0) sockets.
            if (s->refcount == 0 && s->linger_deadline > 0
                && now >= s->linger_deadline) {
                tcpip_notify_socket_now(s);
                tcpip_socket_teardown(s);
                continue;
            }

            // Dedicated RFC 9293 zero-window persist timer: probes with capped
            // exponential backoff (500ms..60s) without consuming RTO retries
            // or collapsing congestion state.
            if (s->persist_active
                && (s->tcp_state == TCP_ESTABLISHED
                    || s->tcp_state == TCP_CLOSE_WAIT
                    || s->tcp_state == TCP_FIN_WAIT_1
                    || s->tcp_state == TCP_CLOSING
                    || s->tcp_state == TCP_LAST_ACK)
                && s->send_buf_len > 0) {
                if (s->snd_wnd > 0) {
                    s->persist_active = 0;
                    s->persist_probe_sent = 0;
                    s->persist_time = 0;
                    s->persist_backoff_ms = 0;
                    s->persist_probes = 0;
                    tcpip_tcp_transmit(s);
                } else if (s->persist_time > 0 && now >= s->persist_time) {
                    tcpip_tcp_send_zwp(s);
                    s->persist_probes++;
                    uint32_t next_bo = s->persist_backoff_ms
                        ? (s->persist_backoff_ms * 2U) : TCP_PERSIST_INIT_MS;
                    if (next_bo < TCP_PERSIST_INIT_MS) next_bo = TCP_PERSIST_INIT_MS;
                    if (next_bo > TCP_PERSIST_MAX_MS) next_bo = TCP_PERSIST_MAX_MS;
                    s->persist_backoff_ms = next_bo;
                    s->persist_time = now + next_bo;
                }
                continue;
            }

            if ((s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)
                && s->send_buf_len > 0 && s->retransmit_time > 0
                && now >= s->retransmit_time) {
                if (s->retransmit_count < TCP_MAX_RETRIES) {
                    // RFC 5681 RTO collapse + exponential backoff (PERF-NET-01).
                    uint32_t mss = s->peer_mss ? (uint32_t)s->peer_mss
                        : (s->peer_is_v6 ? TCP_MSS_V6 : TCP_MSS);
                    if (s->snd_wnd > 0) {
                        uint32_t half = s->snd_nxt_off / 2U;
                        s->ssthresh = half > (2U * mss) ? half : (2U * mss);
                        s->cwnd = mss;
                    }
                    s->in_recovery = 0;
                    s->bytes_acked = 0;
                    s->dup_ack_count = 0;
                    s->rtt_measuring = 0;
                    // RFC 6675 §5.1: Clear SACK scoreboard on RTO (peer may renege).
                    tcpip_tcp_sack_clear(s);
                    tcpip_tcp_retransmit_una(s);
                    s->retransmit_count++;
                    uint32_t next_rto = s->rto_ms ? (s->rto_ms * 2U) : (TCP_RTO_INIT_MS * 2U);
                    if (next_rto > TCP_RTO_MAX_MS) next_rto = TCP_RTO_MAX_MS;
                    s->rto_ms = next_rto;
                    s->retransmit_time = now + next_rto;
                } else {
                    s->last_error = NEVA_STATUS_TIMED_OUT;
                    tcpip_tcp_hash_remove(s);
                    s->tcp_state = TCP_CLOSED;
                    s->retransmit_time = 0;
                    if (s->refcount == 0) {
                        tcpip_notify_socket_now(s);
                        tcpip_socket_teardown(s);
                    } else {
                        tcpip_notify_socket(s);
                    }
                }
                continue;
            }

            if (s->tcp_state == TCP_TIME_WAIT
                && s->retransmit_time > 0 && now >= s->retransmit_time) {
                if (s->refcount == 0) {
                    tcpip_notify_socket_now(s);
                    tcpip_socket_teardown(s);
                } else {
                    tcpip_notify_socket(s);
                    tcpip_tcp_hash_remove(s);
                    tcpip_free_ooo_queue(s);
                    s->tcp_state = TCP_CLOSED;
                    s->retransmit_time = 0;
                }
                continue;
            }

            // Retain RTO retransmission in FIN_WAIT_1 / CLOSING / LAST_ACK even
            // when refcount == 0 (bounded by linger_deadline checked above).
            if ((s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_CLOSING
                 || s->tcp_state == TCP_LAST_ACK)
                && s->retransmit_time > 0 && now >= s->retransmit_time) {
                if (s->retransmit_count < TCP_MAX_RETRIES) {
                    tcpip_tcp_sack_clear(s);
                    tcpip_tcp_retransmit_una(s);
                    s->retransmit_count++;
                    uint32_t next_rto = s->rto_ms ? (s->rto_ms * 2U) : (TCP_RTO_INIT_MS * 2U);
                    if (next_rto > TCP_RTO_MAX_MS) next_rto = TCP_RTO_MAX_MS;
                    s->rto_ms = next_rto;
                    s->retransmit_time = now + next_rto;
                } else {
                    s->last_error = NEVA_STATUS_TIMED_OUT;
                    tcpip_tcp_hash_remove(s);
                    s->tcp_state = TCP_CLOSED;
                    s->retransmit_time = 0;
                    if (s->refcount == 0) {
                        tcpip_notify_socket_now(s);
                        tcpip_socket_teardown(s);
                    } else {
                        tcpip_notify_socket(s);
                    }
                }
            }
        }
    }
}

static int dispatch_ipc_message(IpcMessage* msg) {
    if (msg->method == TCPIP_INTERNAL_RX_WAKE) {
        uint32_t rx_tid = __atomic_load_n(&g_rx_tid, __ATOMIC_ACQUIRE);
        if (msg->from_pid == g_my_pid || (rx_tid != 0 && msg->from_pid == rx_tid)) {
            if (msg->handle != 0) (void)sys_handle_close(msg->handle);
            sys_ipc_reply(0, 0);
            return 1;
        }
        if (msg->handle != 0) (void)sys_handle_close(msg->handle);
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return 0;
    }
    if (msg->method == TCPIP_INTERNAL_TIMER_WAKE) {
        uint32_t timer_tid = __atomic_load_n(&g_timer_tid, __ATOMIC_ACQUIRE);
        if (msg->from_pid == g_my_pid || (timer_tid != 0 && msg->from_pid == timer_tid)) {
            if (msg->handle != 0) (void)sys_handle_close(msg->handle);
            // Process timers and advance g_next_timer_ms BEFORE replying so
            // timer_wake_thread never re-observes the already-expired deadline.
            (void)tcpip_refresh_now_ms();
            tcpip_notify_begin_batch();
            process_timers();
            (void)tcpip_drain_loopback();
            (void)tcpip_drain_loopback6();
            (void)tcpip_net_flush_tx();
            (void)tcpip_tcp_resume_stalled();
            (void)tcpip_net_flush_tx();
            tcpip_notify_flush_batch();
            update_next_timer_deadline();
            sys_ipc_reply(0, 0);
            return 1;
        }
        if (msg->handle != 0) (void)sys_handle_close(msg->handle);
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return 0;
    }
    if (msg->method == TCPIP_INTERNAL_GRANT_PORT22) {
        uint32_t act_tid = __atomic_load_n(&g_act_tid, __ATOMIC_ACQUIRE);
        if (msg->handle != 0) (void)sys_handle_close(msg->handle);
        if (msg->from_pid == g_my_pid || (act_tid != 0 && msg->from_pid == act_tid)) {
            tcpip_grant_port22((uint32_t)msg->arg0);
            sys_ipc_reply(0, 0);
            return 1;
        }
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return 0;
    }
    tcpip_handle_request(msg);
    return 1;
}

void main(void) {
    g_my_pid = sys_getpid();
    g_system_h = startup_handle("system", 0);
    (void)tcpip_refresh_now_ms();
    tcpip_tcp_init();
    tcpip_init_entropy();

    g_endpoint = sys_ipc_endpoint_create();
    int64_t timer_ev = sys_event_create(0, 1);
    if (!g_system_h || !g_endpoint || timer_ev <= 0 || timer_ev > UINT32_MAX
        || spawn_helper_thread(activation_thread, g_act_stack,
                               sizeof(g_act_stack), &g_act_tid) < 0) {
        neva_log_err("tcpipd: activation binding failed");
        sys_exit(1);
    }
    g_timer_wake_event = (uint32_t)timer_ev;

    int act_state = 0;
    while ((act_state = __atomic_load_n(&g_activation_ready, __ATOMIC_ACQUIRE))
           == 0) {
        sys_yield();
    }
    if (act_state < 0) {
        neva_log_err("tcpipd: activation binding failed");
        sys_exit(1);
    }

    neva_log_u64(NEVA_LOG_INFO, "tcpipd: started, pid=", g_my_pid);

    g_net_h = startup_handle("net.driver", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (g_net_h != 0 && tcpip_net_open_ring() == 0) {
#ifdef TCPIP_ENABLE_SELF_TEST
        uint32_t ring_magic = g_net_ring->magic;
        g_net_ring->magic = 0;
        NevaServiceResult corrupt = sys_service_call(
            g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        g_net_ring->magic = ring_magic;
        if (corrupt.status != NEVA_STATUS_INVALID_ARGUMENT) sys_exit(1);
        neva_log_ok("NET_RING_CORRUPTION: fail-closed PASS");
#endif
        neva_log_ok("NET_PACKET_RING: bounded shared transport PASS");
        char mac[18];
        const char* hex = "0123456789ABCDEF";
        for (int i = 0; i < 6; i++) {
            mac[i * 3] = hex[(g_mac[i] >> 4) & 0xFU];
            mac[i * 3 + 1] = hex[g_mac[i] & 0xFU];
            mac[i * 3 + 2] = (i < 5) ? ':' : '\0';
        }
        neva_log_kv(NEVA_LOG_INFO, "tcpipd: MAC=", mac);

        // Mix hardware MAC into boot secret now that it is known.
        tcpip_init_entropy();

        g_net_ready = 1;
        g_gateway_ip = pack_ip(10, 0, 2, 2);
        g_subnet_mask = pack_ip(255, 255, 255, 0);
        g_dns_ip = pack_ip(10, 0, 2, 3);
        tcpip_ipv6_init();
        tcpip_dhcp_start();
        (void)tcpip_net_flush_tx();
        if (spawn_helper_thread(rx_wake_thread, g_rx_stack,
                                sizeof(g_rx_stack), &g_rx_tid) < 0) {
            sys_exit(1);
        }
    } else {
        neva_log_ok("tcpipd: headless ready");
    }

    update_next_timer_deadline();
    if (spawn_helper_thread(timer_wake_thread, g_timer_stack,
                            sizeof(g_timer_stack), &g_timer_tid) < 0) {
        sys_exit(1);
    }
    if (!notify_ready()) sys_exit(1);

    while (1) {
        int busy = 1;
        while (busy) {
            busy = 0;
            // Snapshot monotonic time once per busy turn (SILT-H30).
            uint64_t now = tcpip_refresh_now_ms();

            tcpip_notify_begin_batch();
            if (drain_packets()) busy = 1;
            if (tcpip_drain_loopback()) busy = 1;
            if (tcpip_drain_loopback6()) busy = 1;
            tcpip_notify_flush_batch();

            // Bound IPC polling per pass to avoid starving RX/loopback/TX flush.
            IpcMessage msg;
            uint32_t ipc_budget = 32U;
            while (ipc_budget > 0 && sys_ipc_poll(&msg) != (uint64_t)-1) {
                if (dispatch_ipc_message(&msg)) busy = 1;
                ipc_budget--;
            }
            if (ipc_budget == 0) busy = 1;

            tcpip_notify_begin_batch();
            if (tcpip_drain_loopback()) busy = 1;
            if (tcpip_drain_loopback6()) busy = 1;

            // Only run timer sweep when a deadline is due or every 10 ms under sustained load.
            if (now >= g_prev_timer_ms
                || (now >= g_last_timer_run_ms && (now - g_last_timer_run_ms) >= 10U)) {
                process_timers();
            } else if (tcpip_mask_any(g_ack_pending_mask)) {
                tcpip_tcp_flush_acks(now, 0);
            }

            // Coalesce TX kick once per turn, then resume any backpressured sockets (SILT-H28/C15).
            (void)tcpip_net_flush_tx();
            if (tcpip_mask_any(g_tx_stalled_mask)) {
                if (tcpip_tcp_resume_stalled()) {
                    busy = 1;
                    (void)tcpip_net_flush_tx();
                }
            }
            tcpip_notify_flush_batch();
        }
        update_next_timer_deadline();

        // Dekker handshake with rx_wake_thread so we never miss an RX wake.
        __atomic_store_n(&g_main_sleeping, 1U, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (g_net_ready && tcpip_net_rx_has_pending()) {
            __atomic_store_n(&g_main_sleeping, 0U, __ATOMIC_RELEASE);
            continue;
        }
        IpcMessage msg;
        uint32_t rc = sys_ipc_recv(&msg);
        __atomic_store_n(&g_main_sleeping, 0U, __ATOMIC_RELEASE);
        if (rc != UINT32_MAX) {
            (void)tcpip_refresh_now_ms();
            (void)dispatch_ipc_message(&msg);
        }
    }
}
