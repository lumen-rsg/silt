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
uint8_t       g_sock_send_bufs[MAX_SOCKETS][SOCK_BUF_CAP];
uint8_t       g_sock_recv_bufs[MAX_SOCKETS][SOCK_BUF_CAP];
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

static uint32_t g_endpoint;
static int g_activation_ready;
static int g_timers_active;
static uint8_t g_act_stack[16384] __attribute__((aligned(16)));
static uint8_t g_rx_stack[16384] __attribute__((aligned(16)));
static uint8_t g_timer_stack[16384] __attribute__((aligned(16)));

static void activation_thread(uint64_t arg) {
    (void)arg;
    uint32_t act = neva_activation_bind();
    __atomic_store_n(&g_activation_ready, act ? 1 : -1, __ATOMIC_RELEASE);
    if (!act) sys_thread_exit(1, 0, 0);
    while (1) {
        neva_activation_serve_once(act, g_endpoint, NEVA_DEADLINE_INFINITE);
    }
}

static void rx_wake_thread(uint64_t arg) {
    (void)arg;
    while (1) {
        if (sys_event_wait(g_net_event_h, NEVA_DEADLINE_INFINITE, 0)
            == NEVA_STATUS_OK) {
            (void)sys_ipc_call(g_endpoint, TCPIP_INTERNAL_RX_WAKE, 0, 0, 0);
        }
    }
}

static void timer_wake_thread(uint64_t arg) {
    (void)arg;
    while (1) {
        int active = __atomic_load_n(&g_timers_active, __ATOMIC_ACQUIRE);
        sys_sleep(active ? 50U : 1000U);
        if (__atomic_load_n(&g_timers_active, __ATOMIC_ACQUIRE)) {
            (void)sys_ipc_call(g_endpoint, TCPIP_INTERNAL_TIMER_WAKE, 0, 0, 0);
        }
    }
}

static void update_timers_active(void) {
    int active = (g_net_ready && g_arp_pending_ip != 0)
        || (g_net_ready && g_dhcp_state > 0 && g_dhcp_state < 4);
    if (!active) {
        for (int i = 0; i < MAX_SOCKETS; i++) {
            const Socket* s = &g_sockets[i];
            if (!s->active || s->type != SOCK_STREAM) continue;
            if (s->tcp_state == TCP_SYN_SENT || s->tcp_state == TCP_TIME_WAIT
                || (s->refcount == 0
                    && (s->tcp_state == TCP_FIN_WAIT_1
                        || s->tcp_state == TCP_FIN_WAIT_2
                        || s->tcp_state == TCP_CLOSING
                        || s->tcp_state == TCP_LAST_ACK)
                    && s->retransmit_time > 0)
                || ((s->tcp_state == TCP_ESTABLISHED
                     || s->tcp_state == TCP_CLOSE_WAIT)
                    && s->send_buf_len > 0 && s->retransmit_time > 0)) {
                active = 1;
                break;
            }
        }
    }
    __atomic_store_n(&g_timers_active, active, __ATOMIC_RELEASE);
}

static int spawn_helper_thread(void (*entry)(uint64_t), uint8_t* stack,
                               size_t stack_size) {
    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .entry = (uint64_t)(uintptr_t)entry,
        .stack = (uint64_t)(uintptr_t)(stack + stack_size),
    };
    return sys_thread_create(&req) > 0 ? 0 : -1;
}


static void process_frame(const uint8_t* frame, uint32_t len) {
    NetPacketView packet;
    if (net_packet_parse(frame, len, &packet) < 0) return;
    switch (packet.ethertype) {
    case ETH_TYPE_ARP:
        tcpip_arp_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    case ETH_TYPE_IPV4:
        if (packet.ip_protocol == IP_PROTO_UDP
            && packet.source_port == 67 && packet.destination_port == 68) {
            tcpip_dhcp_process(packet.payload, (uint32_t)packet.payload_size);
            return;
        }
        tcpip_ipv4_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    default:
        break;
    }
}

static int drain_packets(void) {
    if (!g_net_ready) return 0;
    uint8_t buf[FRAME_BUF_SIZE];
    int processed = 0;
    while (1) {
        int len = tcpip_net_recv(buf, sizeof(buf));
        if (len <= 0) break;
        process_frame(buf, (uint32_t)len);
        processed = 1;
    }
    if (processed) tcpip_tcp_flush_acks();
    return processed;
}

static void process_timers(void) {
    uint64_t now = tcpip_uptime_ms();

    if (g_net_ready && g_arp_pending_ip != 0 && now >= g_arp_pending_time) {
        if (g_arp_pending_count < 3) {
            g_arp_pending_count++;
            g_arp_pending_time = now + 200U;
            tcpip_arp_send_request(g_arp_pending_ip);
        } else {
            g_arp_pending_ip = 0;
            g_arp_pending_count = 0;
        }
    }

    if (g_net_ready && g_dhcp_state > 0 && g_dhcp_state < 4
        && now >= g_dhcp_retry_time) {
        if (g_dhcp_retries < DHCP_MAX_RETRIES) {
            g_dhcp_retries++;
            g_dhcp_retry_time = now + DHCP_RETRY_MS;
            tcpip_dhcp_build_packet(DHCPDISCOVER, 0);
        }
    }

    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM) continue;

        if (s->tcp_state == TCP_SYN_SENT && now >= s->retransmit_time) {
            if (s->retransmit_count < TCP_MAX_RETRIES) {
                tcpip_tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->seq_num - 1U, 0, TCP_SYN, NULL, 0);
                s->retransmit_count++;
                s->retransmit_time = now + TCP_RETRANSMIT_MS;
            } else {
                s->last_error = NEVA_STATUS_TIMED_OUT;
                s->tcp_state = TCP_CLOSED;
                tcpip_notify_state();
            }
        }

        if ((s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)
            && s->send_buf_len > 0 && s->retransmit_time > 0
            && now >= s->retransmit_time) {
            if (s->retransmit_count < TCP_MAX_RETRIES) {
                uint32_t seg = s->send_buf_len > TCP_MSS ? TCP_MSS : s->send_buf_len;
                tcpip_tcp_send_segment_win(s->local_ip, s->remote_ip,
                                           s->local_port, s->remote_port,
                                           s->send_una_seq, s->ack_num,
                                           TCP_ACK | TCP_PSH, g_sock_send_bufs[i],
                                           (uint16_t)seg, tcpip_socket_window(s));
                s->retransmit_count++;
                s->retransmit_time = now + TCP_RETRANSMIT_MS;
            } else {
                s->last_error = NEVA_STATUS_TIMED_OUT;
                s->tcp_state = TCP_CLOSED;
                tcpip_notify_state();
            }
        }

        if ((s->tcp_state == TCP_TIME_WAIT
             || (s->refcount == 0
                 && (s->tcp_state == TCP_FIN_WAIT_1
                     || s->tcp_state == TCP_FIN_WAIT_2
                     || s->tcp_state == TCP_CLOSING
                     || s->tcp_state == TCP_LAST_ACK)))
            && s->retransmit_time > 0 && now >= s->retransmit_time) {
            tcpip_free_ooo_queue(s);
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
    }
}


void main(void) {
    g_my_pid = sys_getpid();
    g_system_h = startup_handle("system", 0);
    g_endpoint = sys_ipc_endpoint_create();
    if (!g_system_h || !g_endpoint
        || spawn_helper_thread(activation_thread, g_act_stack,
                               sizeof(g_act_stack)) < 0) {
        neva_log_err("tcpipd: activation binding failed");
        sys_exit(1);
    }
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
        uint32_t ring_magic = g_net_ring->magic;
        g_net_ring->magic = 0;
        NevaServiceResult corrupt = sys_service_call(
            g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        g_net_ring->magic = ring_magic;
        if (corrupt.status != NEVA_STATUS_INVALID_ARGUMENT) sys_exit(1);

        neva_log_ok("NET_RING_CORRUPTION: fail-closed PASS");
        neva_log_ok("NET_PACKET_RING: bounded shared transport PASS");
        char mac[18];
        const char* hex = "0123456789ABCDEF";
        for (int i = 0; i < 6; i++) {
            mac[i * 3] = hex[(g_mac[i] >> 4) & 0xFU];
            mac[i * 3 + 1] = hex[g_mac[i] & 0xFU];
            mac[i * 3 + 2] = (i < 5) ? ':' : '\0';
        }
        neva_log_kv(NEVA_LOG_INFO, "tcpipd: MAC=", mac);

        g_net_ready = 1;
        g_gateway_ip = pack_ip(10, 0, 2, 2);
        g_subnet_mask = pack_ip(255, 255, 255, 0);
        g_dns_ip = pack_ip(10, 0, 2, 3);
        tcpip_dhcp_start();
        if (spawn_helper_thread(rx_wake_thread, g_rx_stack,
                                sizeof(g_rx_stack)) < 0) {
            sys_exit(1);
        }
    } else {
        neva_log_ok("tcpipd: headless ready");
    }

    if (spawn_helper_thread(timer_wake_thread, g_timer_stack,
                            sizeof(g_timer_stack)) < 0) {
        sys_exit(1);
    }
    if (!notify_ready()) sys_exit(1);

    while (1) {
        int busy = 1;
        while (busy) {
            busy = 0;
            if (drain_packets()) busy = 1;
            if (tcpip_drain_loopback()) busy = 1;
            IpcMessage msg;
            while (sys_ipc_poll(&msg) != (uint64_t)-1) {
                if (msg.method == TCPIP_INTERNAL_RX_WAKE
                    || msg.method == TCPIP_INTERNAL_TIMER_WAKE) {
                    sys_ipc_reply(0, 0);
                } else {
                    tcpip_handle_request(&msg);
                }
                busy = 1;
            }
            if (tcpip_drain_loopback()) busy = 1;
            process_timers();
        }
        update_timers_active();
        IpcMessage msg;
        if (sys_ipc_recv(&msg) != UINT32_MAX) {
            if (msg.method == TCPIP_INTERNAL_RX_WAKE
                || msg.method == TCPIP_INTERNAL_TIMER_WAKE) {
                sys_ipc_reply(0, 0);
            } else {
                tcpip_handle_request(&msg);
            }
        }
    }
}
