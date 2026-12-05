#include "tcpipd_internal.h"

int tcpip_ipv4_send(uint32_t dst_ip, uint8_t protocol,
                     const uint8_t* payload, uint32_t len) {
    if (is_loopback_ip(dst_ip) || (g_ip != 0 && dst_ip == g_ip)) {
        if (g_lo_count >= LO_QUEUE_CAP
            || len > sizeof(g_lo_queue[0].data)) {
            return -1;
        }
        uint32_t slot = (g_lo_head + g_lo_count) % LO_QUEUE_CAP;
        g_lo_queue[slot].src_ip = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
        g_lo_queue[slot].dst_ip = dst_ip;
        g_lo_queue[slot].protocol = protocol;
        g_lo_queue[slot].len = (uint16_t)len;
        if (len > 0) memcpy(g_lo_queue[slot].data, payload, len);
        g_lo_count++;
        return 0;
    }

    if (!g_net_ready) return -1;

    uint8_t pkt[FRAME_BUF_SIZE - sizeof(EthHeader)];
    if (sizeof(Ipv4Header) + len > sizeof(pkt)) return -1;

    Ipv4Header* ip = (Ipv4Header*)pkt;
    ip->version_ihl = IP_VERSION_IHL;
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)(sizeof(Ipv4Header) + len));
    ip->id = htons(g_ip_id++);
    ip->flags_offset = 0;
    ip->ttl = 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    ip->src_ip = htonl(g_ip);
    ip->dst_ip = htonl(dst_ip);
    ip->checksum = htons(tcpip_compute_checksum((const uint8_t*)ip, sizeof(Ipv4Header)));
    if (len > 0) memcpy(pkt + sizeof(Ipv4Header), payload, len);

    uint32_t pkt_len = (uint32_t)sizeof(Ipv4Header) + len;
    if (dst_ip == 0xFFFFFFFFU) {
        uint8_t bcast[ETH_ADDR_LEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        return tcpip_eth_send(bcast, ETH_TYPE_IPV4, pkt, pkt_len);
    }

    uint32_t route_ip = dst_ip;
    if ((dst_ip & g_subnet_mask) != (g_ip & g_subnet_mask)) {
        route_ip = g_gateway_ip;
    }
    const uint8_t* dst_mac = tcpip_arp_resolve(route_ip);
    if (!dst_mac) {
        for (int i = 0; i < ARP_PENDING_PKTS; i++) {
            if (!g_arp_pending[i].used) {
                g_arp_pending[i].used = 1;
                g_arp_pending[i].route_ip = route_ip;
                g_arp_pending[i].len = pkt_len;
                memcpy(g_arp_pending[i].pkt, pkt, pkt_len);
                break;
            }
        }
        return 0;
    }
    return tcpip_eth_send(dst_mac, ETH_TYPE_IPV4, pkt, pkt_len);
}

// ============================================================================
// ICMP
// ============================================================================

static void icmp_send_echo_reply(uint32_t dst_ip, uint16_t id,
                                  uint16_t seq, const uint8_t* data,
                                  uint32_t data_len) {
    uint8_t buf[128];
    uint32_t total = (uint32_t)sizeof(IcmpHeader) + data_len;
    if (total > sizeof(buf)) {
        data_len = (uint32_t)sizeof(buf) - (uint32_t)sizeof(IcmpHeader);
        total = sizeof(buf);
    }
    IcmpHeader* icmp = (IcmpHeader*)buf;
    icmp->type = ICMP_TYPE_ECHO_REPLY;
    icmp->code = 0;
    icmp->checksum = 0;
    icmp->id = id;
    icmp->seq = seq;
    if (data_len > 0) memcpy(buf + sizeof(IcmpHeader), data, data_len);
    icmp->checksum = htons(tcpip_compute_checksum(buf, total));
    (void)tcpip_ipv4_send(dst_ip, IP_PROTO_ICMP, buf, total);
}

static void icmp_process(uint32_t src_ip, const uint8_t* data, uint32_t len) {
    if (len < sizeof(IcmpHeader)) return;
    const IcmpHeader* icmp = (const IcmpHeader*)data;
    if (icmp->type == ICMP_TYPE_ECHO_REQUEST && icmp->code == 0) {
        icmp_send_echo_reply(src_ip, icmp->id, icmp->seq,
                             data + sizeof(IcmpHeader),
                             len - (uint32_t)sizeof(IcmpHeader));
    }
}


void tcpip_ipv4_deliver_payload(uint32_t src_ip, uint32_t dst_ip,
                                 uint8_t protocol, const uint8_t* payload,
                                 uint32_t payload_len) {
    switch (protocol) {
    case IP_PROTO_ICMP:
        icmp_process(src_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        tcpip_udp_process(src_ip, dst_ip, payload, payload_len);
        break;
    case IP_PROTO_TCP:
        tcpip_tcp_process(src_ip, dst_ip, payload, payload_len);
        break;
    default:
        break;
    }
}

void tcpip_ipv4_process(const uint8_t* data, uint32_t len) {
    if (len < sizeof(Ipv4Header)) return;
    const Ipv4Header* ip = (const Ipv4Header*)data;
    uint16_t total_len = ntohs(ip->total_len);
    if (total_len > len) return;
    uint8_t hdr_len = (uint8_t)((ip->version_ihl & 0x0FU) * 4U);
    if (hdr_len < sizeof(Ipv4Header) || hdr_len > total_len) return;

    uint32_t dst_ip = ntohl(ip->dst_ip);
    if (dst_ip != g_ip && dst_ip != 0xFFFFFFFFU && !is_loopback_ip(dst_ip)) return;
    uint32_t src_ip = ntohl(ip->src_ip);
    tcpip_ipv4_deliver_payload(src_ip, dst_ip, ip->protocol,
                         data + hdr_len, total_len - hdr_len);
}

int tcpip_drain_loopback(void) {
    int processed = 0;
    uint32_t budget = g_lo_count;
    while (budget > 0 && g_lo_count > 0) {
        LoopbackPkt pkt = g_lo_queue[g_lo_head];
        g_lo_head = (g_lo_head + 1U) % LO_QUEUE_CAP;
        g_lo_count--;
        budget--;
        processed = 1;
        tcpip_ipv4_deliver_payload(pkt.src_ip, pkt.dst_ip, pkt.protocol,
                             pkt.data, pkt.len);
    }
    return processed;
}

