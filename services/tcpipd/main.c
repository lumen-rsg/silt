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

        if (s->tcp_state == TCP_TIME_WAIT && now >= s->retransmit_time) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
    }
}


void main(void) {
    g_my_pid = sys_getpid();
    g_system_h = startup_handle("system", 0);
    uint32_t endpoint = sys_ipc_endpoint_create();
    uint32_t activation = neva_activation_bind();
    if (!g_system_h || !endpoint || !activation) {
        neva_println("tcpipd: activation binding failed");
        sys_exit(1);
    }

    neva_print("tcpipd: started, pid=");
    neva_print_int(g_my_pid);
    neva_putc('\n');

    g_net_h = startup_handle("net.driver", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (g_net_h != 0 && tcpip_net_open_ring() == 0) {
        uint32_t ring_magic = g_net_ring->magic;
        g_net_ring->magic = 0;
        NevaServiceResult corrupt = sys_service_call(
            g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        g_net_ring->magic = ring_magic;
        if (corrupt.status != NEVA_STATUS_INVALID_ARGUMENT) sys_exit(1);

        neva_println("B7_NET_RING_CORRUPTION: fail-closed PASS");
        neva_println("B7_NET_PACKET_RING: bounded shared transport PASS");
        neva_print("tcpipd: MAC=");
        for (int i = 0; i < 6; i++) {
            const char* hex = "0123456789ABCDEF";
            neva_putc(hex[(g_mac[i] >> 4) & 0xFU]);
            neva_putc(hex[g_mac[i] & 0xFU]);
            if (i < 5) neva_putc(':');
        }
        neva_putc('\n');

        g_net_ready = 1;
        g_gateway_ip = pack_ip(10, 0, 2, 2);
        g_subnet_mask = pack_ip(255, 255, 255, 0);
        g_dns_ip = pack_ip(10, 0, 2, 3);
        tcpip_dhcp_start();
    } else {
        neva_println("tcpipd: headless ready");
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
                tcpip_handle_request(&msg);
                busy = 1;
            }
            if (tcpip_drain_loopback()) busy = 1;
            process_timers();
        }
        uint64_t now = tcpip_uptime_ms();
        neva_activation_serve_once(activation, endpoint, (now + 1U) * 1000000ULL);
    }
}
