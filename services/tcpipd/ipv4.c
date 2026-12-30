#include "tcpipd_internal.h"

static void build_ipv4_header(Ipv4Header* ip, uint32_t src_ip, uint32_t dst_ip,
                              uint8_t protocol, uint32_t payload_len) {
    ip->version_ihl = IP_VERSION_IHL;
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)(sizeof(Ipv4Header) + payload_len));
    ip->id = htons(g_ip_id++);
    ip->flags_offset = 0;
    ip->ttl = 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    ip->src_ip = htonl(src_ip);
    ip->dst_ip = htonl(dst_ip);
    ip->checksum = htons(tcpip_compute_checksum((const uint8_t*)ip, sizeof(Ipv4Header)));
}

int tcpip_ipv4_send_from(uint32_t src_ip, uint32_t dst_ip, uint8_t protocol,
                         const uint8_t* payload, uint32_t len) {
    if (is_loopback_ip(dst_ip) || (g_ip != 0 && dst_ip == g_ip)) {
        if (g_lo_count >= LO_QUEUE_CAP
            || len > sizeof(g_lo_queue[0].data)) {
            return -1;
        }
        uint32_t eff_src = src_ip ? src_ip : (is_loopback_ip(dst_ip) ? dst_ip : g_ip);
        uint32_t slot = (g_lo_head + g_lo_count) % LO_QUEUE_CAP;
        g_lo_queue[slot].src_ip = eff_src;
        g_lo_queue[slot].dst_ip = dst_ip;
        g_lo_queue[slot].protocol = protocol;
        g_lo_queue[slot].len = (uint16_t)len;
        if (len > 0) memcpy(g_lo_queue[slot].data, payload, len);
        g_lo_count++;
        return 0;
    }

    if (!g_net_ready) return -1;
    if (len > FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)) return -1;
    uint32_t pkt_len = (uint32_t)sizeof(Ipv4Header) + len;

    uint32_t eff_src = src_ip ? src_ip : g_ip;
    uint8_t bcast[ETH_ADDR_LEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    const uint8_t* dst_mac = NULL;
    uint32_t route_ip = dst_ip;

    if (dst_ip == 0xFFFFFFFFU) {
        dst_mac = bcast;
    } else {
        if ((dst_ip & g_subnet_mask) != (g_ip & g_subnet_mask)) {
            route_ip = g_gateway_ip;
        }
        dst_mac = tcpip_arp_resolve(route_ip);
    }

    if (!dst_mac) {
        for (int i = 0; i < ARP_PENDING_PKTS; i++) {
            if (!g_arp_pending[i].used) {
                g_arp_pending[i].used = 1;
                g_arp_pending[i].route_ip = route_ip;
                g_arp_pending[i].len = pkt_len;
                build_ipv4_header((Ipv4Header*)g_arp_pending[i].pkt,
                                  eff_src, dst_ip, protocol, len);
                if (len > 0) {
                    memcpy(g_arp_pending[i].pkt + sizeof(Ipv4Header), payload, len);
                }
                break;
            }
        }
        return 0;
    }

    // Fast path: write Ethernet + IPv4 headers and payload directly into the TX ring slot.
    uint32_t raw_total = (uint32_t)sizeof(EthHeader) + pkt_len;
    uint32_t total = raw_total < 64U ? 64U : raw_total;
    uint32_t slot = 0;
    uint8_t* frame = tcpip_net_tx_acquire(total, &slot);
    if (!frame) return -1;

    EthHeader* eth = (EthHeader*)frame;
    memcpy(eth->dst, dst_mac, ETH_ADDR_LEN);
    memcpy(eth->src, g_mac, ETH_ADDR_LEN);
    eth->type = htons(ETH_TYPE_IPV4);
    build_ipv4_header((Ipv4Header*)(frame + sizeof(EthHeader)),
                      eff_src, dst_ip, protocol, len);
    if (len > 0) {
        memcpy(frame + sizeof(EthHeader) + sizeof(Ipv4Header), payload, len);
    }
    if (total > raw_total) {
        memset(frame + raw_total, 0, total - raw_total);
    }
    return tcpip_net_tx_commit(slot, total);
}

int tcpip_ipv4_send(uint32_t dst_ip, uint8_t protocol,
                    const uint8_t* payload, uint32_t len) {
    return tcpip_ipv4_send_from(0, dst_ip, protocol, payload, len);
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

static int is_subnet_broadcast(uint32_t ip) {
    if (g_ip == 0 || g_subnet_mask == 0 || g_subnet_mask == 0xFFFFFFFFU) {
        return 0;
    }
    return ip == (g_ip | ~g_subnet_mask);
}

static void icmp_process(uint32_t src_ip, uint32_t dst_ip,
                         const uint8_t* data, uint32_t len) {
    if (len < sizeof(IcmpHeader)) return;
    // Verify inbound ICMP checksum (SN-NET-02).
    if (tcpip_compute_checksum(data, len) != 0) return;

    const IcmpHeader* icmp = (const IcmpHeader*)data;
    if (icmp->type == ICMP_TYPE_ECHO_REQUEST && icmp->code == 0) {
        // Drop broadcast/multicast echo requests and invalid source IPs (SN-NET-09).
        if (dst_ip == 0xFFFFFFFFU || (dst_ip >> 24) >= 224U
            || is_subnet_broadcast(dst_ip)) {
            return;
        }
        if (src_ip == 0U || src_ip == 0xFFFFFFFFU || (src_ip >> 24) == 0U
            || (src_ip >> 24) >= 224U || is_subnet_broadcast(src_ip)) {
            return;
        }
        if (is_loopback_ip(src_ip) && !is_loopback_ip(dst_ip)) {
            return;
        }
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
        icmp_process(src_ip, dst_ip, payload, payload_len);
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
    if (!data || len < sizeof(Ipv4Header)) return;
    const Ipv4Header* ip = (const Ipv4Header*)data;
    if ((ip->version_ihl >> 4) != 4U) return;
    uint16_t total_len = ntohs(ip->total_len);
    if (total_len > len) return;
    uint8_t hdr_len = (uint8_t)((ip->version_ihl & 0x0FU) * 4U);
    if (hdr_len < sizeof(Ipv4Header) || hdr_len > total_len) return;
    if ((ntohs(ip->flags_offset) & 0x3FFFU) != 0) return;

    // Verify inbound IPv4 header checksum (SN-NET-02).
    if (tcpip_compute_checksum(data, hdr_len) != 0) return;

    uint32_t dst_ip = ntohl(ip->dst_ip);
    uint32_t src_ip = ntohl(ip->src_ip);

    // Martian filter: reject external NIC frames with 127.0.0.0/8 src or dst (SN-NET-02).
    if (is_loopback_ip(src_ip) || is_loopback_ip(dst_ip)) return;

    // Allow packets addressed to our IP, limited broadcast, or unicast DHCP offers/ACKs
    // received before g_ip is committed.
    int dhcp_boot_udp = (ip->protocol == IP_PROTO_UDP
                         && g_dhcp_state > 0 && g_dhcp_state < 4);
    if (dst_ip != g_ip && dst_ip != 0xFFFFFFFFU && !dhcp_boot_udp) return;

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
