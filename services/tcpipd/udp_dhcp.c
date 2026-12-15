#include "tcpipd_internal.h"

void tcpip_udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                            uint16_t dst_port, const uint8_t* data,
                            uint32_t data_len) {
    uint8_t buf[FRAME_BUF_SIZE];
    if (sizeof(UdpHeader) + data_len > sizeof(buf)) return;
    uint32_t udp_len = (uint32_t)sizeof(UdpHeader) + data_len;

    UdpHeader* udp = (UdpHeader*)buf;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)udp_len);
    udp->checksum = 0;
    if (data_len > 0) memcpy(buf + sizeof(UdpHeader), data, data_len);
    (void)tcpip_ipv4_send(dst_ip, IP_PROTO_UDP, buf, udp_len);
}

static Socket* udp_find_socket(uint32_t dst_ip, uint16_t dst_port) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_DGRAM && s->local_port == dst_port
            && (s->local_ip == 0 || s->local_ip == dst_ip)) {
            return s;
        }
    }
    return NULL;
}

void tcpip_udp_process(uint32_t src_ip, uint32_t dst_ip,
                        const uint8_t* data, uint32_t len) {
    if (len < sizeof(UdpHeader)) return;
    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t udp_len = ntohs(udp->length);

    uint32_t payload_off = (uint32_t)sizeof(UdpHeader);
    uint32_t payload_len = udp_len > payload_off ? udp_len - payload_off : 0;
    if (payload_len > len - payload_off) payload_len = len - payload_off;
    if (payload_len > UDP_PAYLOAD_MAX) payload_len = UDP_PAYLOAD_MAX;

    Socket* s = udp_find_socket(dst_ip, dst_port);
    if (!s) return;

    int slot_idx = -1;
    for (int i = 0; i < MAX_UDP_PACKETS; i++) {
        if (!g_udp_pool[i].used) { slot_idx = i; break; }
    }
    if (slot_idx < 0) return;

    UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
    pkt->used = 1;
    pkt->src_ip = src_ip;
    pkt->src_port = src_port;
    pkt->len = (uint16_t)payload_len;
    pkt->next = -1;
    if (payload_len > 0) memcpy(pkt->data, data + payload_off, payload_len);

    if (s->udp_tail >= 0) g_udp_pool[s->udp_tail].next = slot_idx;
    else s->udp_head = slot_idx;
    s->udp_tail = slot_idx;
    s->udp_count++;
    tcpip_notify_state();
}


uint32_t g_dhcp_server_ip;

static void dhcp_parse_options(const uint8_t* data, uint32_t len) {
    uint32_t pos = 240U;
    while (pos < len) {
        uint8_t opt = data[pos++];
        if (opt == 0) continue;
        if (opt == 255) break;
        if (pos >= len) break;
        uint8_t olen = data[pos++];
        if (pos + olen > len) break;
        if (opt == 1 && olen == 4) {
            g_subnet_mask = ((uint32_t)data[pos] << 24)
                          | ((uint32_t)data[pos + 1] << 16)
                          | ((uint32_t)data[pos + 2] << 8)
                          | (uint32_t)data[pos + 3];
        } else if (opt == 3 && olen >= 4) {
            g_gateway_ip = ((uint32_t)data[pos] << 24)
                         | ((uint32_t)data[pos + 1] << 16)
                         | ((uint32_t)data[pos + 2] << 8)
                         | (uint32_t)data[pos + 3];
        } else if (opt == 6 && olen >= 4) {
            g_dns_ip = ((uint32_t)data[pos] << 24)
                     | ((uint32_t)data[pos + 1] << 16)
                     | ((uint32_t)data[pos + 2] << 8)
                     | (uint32_t)data[pos + 3];
        } else if (opt == 54 && olen == 4) {
            g_dhcp_server_ip = ((uint32_t)data[pos] << 24)
                             | ((uint32_t)data[pos + 1] << 16)
                             | ((uint32_t)data[pos + 2] << 8)
                             | (uint32_t)data[pos + 3];
        }
        pos += olen;
    }
}

void tcpip_dhcp_build_packet(uint8_t msg_type, uint32_t requested_ip) {
    uint8_t pkt[300];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 1;
    pkt[1] = 1;
    pkt[2] = 6;
    pkt[4] = (uint8_t)((g_dhcp_xid >> 24) & 0xFFU);
    pkt[5] = (uint8_t)((g_dhcp_xid >> 16) & 0xFFU);
    pkt[6] = (uint8_t)((g_dhcp_xid >> 8) & 0xFFU);
    pkt[7] = (uint8_t)(g_dhcp_xid & 0xFFU);
    pkt[10] = 0x80;
    memcpy(pkt + 28, g_mac, 6);
    pkt[236] = 0x63;
    pkt[237] = 0x82;
    pkt[238] = 0x53;
    pkt[239] = 0x63;

    int opt = 240;
    pkt[opt++] = 53;
    pkt[opt++] = 1;
    pkt[opt++] = msg_type;
    if (msg_type == DHCPREQUEST) {
        pkt[opt++] = 50;
        pkt[opt++] = 4;
        pkt[opt++] = (uint8_t)((requested_ip >> 24) & 0xFFU);
        pkt[opt++] = (uint8_t)((requested_ip >> 16) & 0xFFU);
        pkt[opt++] = (uint8_t)((requested_ip >> 8) & 0xFFU);
        pkt[opt++] = (uint8_t)(requested_ip & 0xFFU);
        if (g_dhcp_server_ip != 0) {
            pkt[opt++] = 54;
            pkt[opt++] = 4;
            pkt[opt++] = (uint8_t)((g_dhcp_server_ip >> 24) & 0xFFU);
            pkt[opt++] = (uint8_t)((g_dhcp_server_ip >> 16) & 0xFFU);
            pkt[opt++] = (uint8_t)((g_dhcp_server_ip >> 8) & 0xFFU);
            pkt[opt++] = (uint8_t)(g_dhcp_server_ip & 0xFFU);
        }
    }
    pkt[opt++] = 255;
    tcpip_udp_send_packet(0xFFFFFFFFU, 68, 67, pkt, sizeof(pkt));
}

void tcpip_dhcp_process(const uint8_t* data, uint32_t len) {
    if (len < 240 || data[0] != 2) return;
    uint32_t xid = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16)
                 | ((uint32_t)data[6] << 8) | (uint32_t)data[7];
    if (xid != g_dhcp_xid) return;
    if (data[236] != 0x63 || data[237] != 0x82
        || data[238] != 0x53 || data[239] != 0x63) return;

    uint32_t offered_ip = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16)
                        | ((uint32_t)data[18] << 8) | (uint32_t)data[19];
    uint8_t msg_type;
    if (net_dhcp_message_type(data, len, &msg_type) < 0) return;

    if (msg_type == DHCPOFFER && g_dhcp_state == 1) {
        dhcp_parse_options(data, len);
        g_dhcp_state = 2;
        tcpip_dhcp_build_packet(DHCPREQUEST, offered_ip);
        g_dhcp_state = 3;
        g_dhcp_retry_time = tcpip_uptime_ms() + DHCP_RETRY_MS;
    } else if (msg_type == DHCPACK && g_dhcp_state == 3) {
        g_ip = offered_ip;
        dhcp_parse_options(data, len);
        g_dhcp_state = 4;
        char ip[16];
        size_t pos = 0;
        for (int shift = 24; shift >= 0; shift -= 8) {
            uint32_t oct = (g_ip >> (uint32_t)shift) & 0xFFU;
            char num[8];
            int_to_str_buf(oct, num, (int)sizeof(num));
            for (size_t i = 0; num[i] && pos + 1U < sizeof(ip); i++) {
                ip[pos++] = num[i];
            }
            if (shift > 0 && pos + 1U < sizeof(ip)) ip[pos++] = '.';
        }
        ip[pos] = '\0';
        neva_log_kv(NEVA_LOG_OK, "tcpipd: DHCP bound, ip=", ip);
    }
}


void tcpip_dhcp_start(void) {
    g_dhcp_xid = (uint32_t)(tcpip_uptime_ms() ^ ((uint32_t)g_my_pid << 16));
    if (g_dhcp_xid == 0) g_dhcp_xid = 0x53494C54U;
    g_dhcp_state = 1;
    g_dhcp_retries = 0;
    g_dhcp_retry_time = tcpip_uptime_ms() + DHCP_RETRY_MS;
    tcpip_dhcp_build_packet(DHCPDISCOVER, 0);
    neva_log_info("tcpipd: DHCP discover sent");
}

