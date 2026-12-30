#include "tcpipd_internal.h"

static uint16_t udp_checksum(uint32_t src_ip, uint32_t dst_ip,
                             const uint8_t* udp_hdr, uint32_t udp_len) {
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
    pseudo[9] = IP_PROTO_UDP;
    pseudo[10] = (uint8_t)((udp_len >> 8) & 0xFFU);
    pseudo[11] = (uint8_t)(udp_len & 0xFFU);
    tcpip_checksum_accum(&sum, pseudo, 12);
    tcpip_checksum_accum(&sum, udp_hdr, udp_len);
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)~sum;
}

int tcpip_udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                          uint16_t dst_port, const uint8_t* data,
                          uint32_t data_len) {
    if (data_len > UDP_MAX_IPV4_PAYLOAD) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t buf[sizeof(UdpHeader) + UDP_MAX_IPV4_PAYLOAD];
    uint32_t udp_len = (uint32_t)sizeof(UdpHeader) + data_len;

    UdpHeader* udp = (UdpHeader*)buf;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)udp_len);
    udp->checksum = 0;
    if (data_len > 0 && data) memcpy(buf + sizeof(UdpHeader), data, data_len);

    uint32_t eff_src = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
    uint16_t csum = udp_checksum(eff_src, dst_ip, buf, udp_len);
    if (csum == 0) csum = 0xFFFFU;
    udp->checksum = htons(csum);

    return tcpip_ipv4_send_from(eff_src, dst_ip, IP_PROTO_UDP, buf, udp_len) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_IO;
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
    if (!data || len < sizeof(UdpHeader)) return;
    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t udp_len = ntohs(udp->length);

    if (udp_len < sizeof(UdpHeader) || udp_len > len) return;

    // Verify inbound non-zero UDP checksum (SN-NET-02).
    if (udp->checksum != 0 && udp_checksum(src_ip, dst_ip, data, udp_len) != 0) {
        return;
    }

    uint32_t payload_off = (uint32_t)sizeof(UdpHeader);
    uint32_t payload_len = (uint32_t)udp_len - payload_off;

    // Dispatch DHCP replies after IPv4 + UDP checksum validation.
    if (src_port == 67U && dst_port == 68U && g_dhcp_state > 0 && g_dhcp_state < 4) {
        tcpip_dhcp_process(data + payload_off, payload_len);
        return;
    }

    // Reject non-DHCP packets admitted only for DHCP bootstrap.
    if (dst_ip != g_ip && dst_ip != 0xFFFFFFFFU && !is_loopback_ip(dst_ip)) {
        return;
    }

    if (payload_len > UDP_PAYLOAD_MAX) payload_len = UDP_PAYLOAD_MAX;

    Socket* s = udp_find_socket(dst_ip, dst_port);
    if (!s) return;

    // Enforce per-socket UDP queue cap so one socket cannot starve the global pool (SN-NET-07).
    if (s->udp_count >= MAX_UDP_PER_SOCKET) return;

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
    tcpip_notify_socket(s);
}

// ============================================================================
// DHCP Client (SN-NET-06)
// ============================================================================

uint32_t g_dhcp_server_ip;
uint32_t g_dhcp_offered_ip;

typedef struct {
    int      has_subnet;
    uint32_t subnet_mask;
    int      has_gateway;
    uint32_t gateway_ip;
    int      has_dns;
    uint32_t dns_ip;
    int      has_server_id;
    uint32_t server_id;
} DhcpOptions;

static uint32_t read_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

static void dhcp_parse_options(const uint8_t* data, uint32_t len, DhcpOptions* opts) {
    memset(opts, 0, sizeof(*opts));
    uint32_t pos = 240U;
    while (pos < len) {
        uint8_t opt = data[pos++];
        if (opt == 0) continue;
        if (opt == 255) break;
        if (pos >= len) break;
        uint8_t olen = data[pos++];
        if (olen > len - pos) break;
        if (opt == 1 && olen == 4) {
            opts->has_subnet = 1;
            opts->subnet_mask = read_be32(data + pos);
        } else if (opt == 3 && olen >= 4) {
            opts->has_gateway = 1;
            opts->gateway_ip = read_be32(data + pos);
        } else if (opt == 6 && olen >= 4) {
            opts->has_dns = 1;
            opts->dns_ip = read_be32(data + pos);
        } else if (opt == 54 && olen == 4) {
            opts->has_server_id = 1;
            opts->server_id = read_be32(data + pos);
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
    memcpy(pkt + 28, g_mac, ETH_ADDR_LEN);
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
    (void)tcpip_udp_send_packet(0xFFFFFFFFU, 68, 67, pkt, sizeof(pkt));
}

void tcpip_dhcp_process(const uint8_t* data, uint32_t len) {
    if (!data || len < 240U || data[0] != 2U || data[1] != 1U || data[2] != 6U) {
        return;
    }
    uint32_t xid = read_be32(data + 4);
    if (xid != g_dhcp_xid) return;

    // Verify client hardware address matches our MAC (SN-NET-06).
    if (memcmp(data + 28, g_mac, ETH_ADDR_LEN) != 0) return;

    if (data[236] != 0x63 || data[237] != 0x82
        || data[238] != 0x53 || data[239] != 0x63) {
        return;
    }

    uint32_t offered_ip = read_be32(data + 16);
    if (!is_valid_unicast_ip(offered_ip)) return;

    uint8_t msg_type = 0;
    if (net_dhcp_message_type(data, len, &msg_type) < 0) return;

    DhcpOptions opts;
    dhcp_parse_options(data, len, &opts);

    if (msg_type == DHCPOFFER && g_dhcp_state == 1) {
        // Record selected server and offered IP without mutating live network config yet.
        if (!opts.has_server_id || !is_valid_unicast_ip(opts.server_id)) return;
        g_dhcp_server_ip = opts.server_id;
        g_dhcp_offered_ip = offered_ip;
        g_dhcp_state = 2;
        tcpip_dhcp_build_packet(DHCPREQUEST, offered_ip);
        g_dhcp_state = 3;
        g_dhcp_retry_time = tcpip_uptime_ms() + DHCP_RETRY_MS;
    } else if (msg_type == DHCPACK && g_dhcp_state == 3) {
        // Require DHCPACK to match the selected server and offered IP before committing.
        if (g_dhcp_server_ip != 0
            && (!opts.has_server_id || opts.server_id != g_dhcp_server_ip)) {
            return;
        }
        if (g_dhcp_offered_ip != 0 && offered_ip != g_dhcp_offered_ip) {
            return;
        }

        g_ip = offered_ip;
        if (opts.has_subnet && opts.subnet_mask != 0U) {
            g_subnet_mask = opts.subnet_mask;
        }
        if (opts.has_gateway && is_valid_unicast_ip(opts.gateway_ip)) {
            g_gateway_ip = opts.gateway_ip;
        }
        if (opts.has_dns && is_valid_unicast_ip(opts.dns_ip)) {
            g_dns_ip = opts.dns_ip;
        }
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
    // Generate unpredictable 32-bit DHCP XID (SN-NET-03 / SN-NET-06).
    g_dhcp_xid = tcpip_random_u32();
    if (g_dhcp_xid == 0) g_dhcp_xid = 0x53494C54U;
    g_dhcp_server_ip = 0;
    g_dhcp_offered_ip = 0;
    g_dhcp_state = 1;
    g_dhcp_retries = 0;
    g_dhcp_retry_time = tcpip_uptime_ms() + DHCP_RETRY_MS;
    tcpip_dhcp_build_packet(DHCPDISCOVER, 0);
    neva_log_info("tcpipd: DHCP discover sent");
}
