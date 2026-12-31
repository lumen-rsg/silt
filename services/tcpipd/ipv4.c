#include "tcpipd_internal.h"

static inline uint16_t ipv4_hdr20_checksum(const uint8_t* hdr) {
    uint32_t w0, w1, w2, w3, w4;
    memcpy(&w0, hdr + 0, 4);
    memcpy(&w1, hdr + 4, 4);
    memcpy(&w2, hdr + 8, 4);
    memcpy(&w3, hdr + 12, 4);
    memcpy(&w4, hdr + 16, 4);
    uint64_t acc = (uint64_t)w0 + (uint64_t)w1 + (uint64_t)w2
                 + (uint64_t)w3 + (uint64_t)w4;
    return net_csum_fold(acc);
}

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
    ip->checksum = htons(ipv4_hdr20_checksum((const uint8_t*)ip));
}

int tcpip_ipv4_tx_begin(uint32_t src_ip, uint32_t dst_ip, uint8_t protocol,
                        uint32_t payload_len, int is_data, TcpipTxBuf* tx) {
    if (!tx) return -1;
    if (is_loopback_ip(dst_ip) || (g_ip != 0 && dst_ip == g_ip)) {
        uint32_t cap = is_data ? LO_QUEUE_DATA_CAP : LO_QUEUE_CAP;
        if (g_lo_count >= cap || payload_len > sizeof(g_lo_queue[0].data)) {
            return -1;
        }
        uint32_t eff_src = src_ip ? src_ip : (is_loopback_ip(dst_ip) ? dst_ip : g_ip);
        uint32_t slot = (g_lo_head + g_lo_count) & LO_QUEUE_MASK;
        g_lo_queue[slot].src_ip = eff_src;
        g_lo_queue[slot].dst_ip = dst_ip;
        g_lo_queue[slot].protocol = protocol;
        g_lo_queue[slot].len = (uint16_t)payload_len;
        tx->payload = g_lo_queue[slot].data;
        tx->aux_slot = (uint16_t)slot;
        tx->kind = TCPIP_TX_KIND_LOOPBACK;
        tx->is_loopback = 1;
        return 0;
    }

    if (!g_net_ready) return -1;
    if (payload_len > FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)) {
        return -1;
    }
    uint32_t pkt_len = (uint32_t)sizeof(Ipv4Header) + payload_len;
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
                g_arp_pending[i].route_ip = route_ip;
                g_arp_pending[i].len = pkt_len;
                build_ipv4_header((Ipv4Header*)g_arp_pending[i].pkt,
                                  eff_src, dst_ip, protocol, payload_len);
                tx->payload = g_arp_pending[i].pkt + sizeof(Ipv4Header);
                tx->aux_slot = (uint16_t)i;
                tx->kind = TCPIP_TX_KIND_PENDING;
                tx->is_loopback = 0;
                return 0;
            }
        }
        return -1;
    }

    // Fast path: construct Ethernet + IPv4 headers directly into the TX ring slot.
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
                      eff_src, dst_ip, protocol, payload_len);
    if (total > raw_total) {
        memset(frame + raw_total, 0, total - raw_total);
    }
    tx->payload = frame + sizeof(EthHeader) + sizeof(Ipv4Header);
    tx->ring_slot = slot;
    tx->frame_total = total;
    tx->raw_total = raw_total;
    tx->kind = TCPIP_TX_KIND_RING;
    tx->is_loopback = 0;
    return 0;
}

int tcpip_ipv4_tx_commit(TcpipTxBuf* tx) {
    if (!tx) return -1;
    if (tx->kind == TCPIP_TX_KIND_LOOPBACK) {
        g_lo_count++;
        return 0;
    }
    if (tx->kind == TCPIP_TX_KIND_PENDING) {
        g_arp_pending[tx->aux_slot].used = 1;
        return 0;
    }
    return tcpip_net_tx_commit(tx->ring_slot, tx->frame_total);
}

int tcpip_ipv4_send_from(uint32_t src_ip, uint32_t dst_ip, uint8_t protocol,
                         const uint8_t* payload, uint32_t len) {
    if (!payload && len > 0) return -1;
    TcpipTxBuf tx;
    if (tcpip_ipv4_tx_begin(src_ip, dst_ip, protocol, len, 0, &tx) < 0) {
        return -1;
    }
    if (len > 0) memcpy(tx.payload, payload, len);
    return tcpip_ipv4_tx_commit(&tx);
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
    uint32_t max_data = 128U - (uint32_t)sizeof(IcmpHeader);
    if (data_len > max_data) data_len = max_data;
    uint32_t total = (uint32_t)sizeof(IcmpHeader) + data_len;
    TcpipTxBuf tx;
    if (tcpip_ipv4_tx_begin(0, dst_ip, IP_PROTO_ICMP, total, 0, &tx) < 0) return;

    IcmpHeader* icmp = (IcmpHeader*)tx.payload;
    icmp->type = ICMP_TYPE_ECHO_REPLY;
    icmp->code = 0;
    icmp->checksum = 0;
    icmp->id = id;
    icmp->seq = seq;
    if (data_len > 0) memcpy(tx.payload + sizeof(IcmpHeader), data, data_len);
    icmp->checksum = htons(tcpip_compute_checksum(tx.payload, total));
    (void)tcpip_ipv4_tx_commit(&tx);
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
                                uint32_t payload_len, int trusted_loopback) {
    switch (protocol) {
    case IP_PROTO_ICMP:
        icmp_process(src_ip, dst_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        tcpip_udp_process_ex(src_ip, dst_ip, payload, payload_len, trusted_loopback);
        break;
    case IP_PROTO_TCP:
        tcpip_tcp_process_ex(src_ip, dst_ip, payload, payload_len, trusted_loopback);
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
    uint16_t csum = (hdr_len == sizeof(Ipv4Header))
        ? ipv4_hdr20_checksum(data)
        : tcpip_compute_checksum(data, hdr_len);
    if (csum != 0) return;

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
                               data + hdr_len, total_len - hdr_len, 0);
}

int tcpip_drain_loopback(void) {
    if (g_lo_count == 0) return 0;
    int processed = 0;
    uint32_t budget = g_lo_count;
    while (budget > 0 && g_lo_count > 0) {
        uint32_t idx = g_lo_head;
        LoopbackPkt* slot = &g_lo_queue[idx];
        budget--;
        processed = 1;
        if (g_lo_count < LO_QUEUE_CAP) {
            // Zero-copy pointer delivery: head slot remains protected by g_lo_count
            // while at least one free slot exists for reply ACKs/responses (SILT-C15).
            tcpip_ipv4_deliver_payload(slot->src_ip, slot->dst_ip, slot->protocol,
                                       slot->data, slot->len, 1);
            g_lo_head = (g_lo_head + 1U) & LO_QUEUE_MASK;
            g_lo_count--;
        } else {
            // Queue completely full: copy only slot->len bytes before freeing head slot.
            uint32_t src_ip = slot->src_ip;
            uint32_t dst_ip = slot->dst_ip;
            uint8_t protocol = slot->protocol;
            uint16_t pkt_len = slot->len;
            uint8_t copy_buf[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)];
            if (pkt_len > 0) memcpy(copy_buf, slot->data, pkt_len);
            g_lo_head = (g_lo_head + 1U) & LO_QUEUE_MASK;
            g_lo_count--;
            tcpip_ipv4_deliver_payload(src_ip, dst_ip, protocol,
                                       copy_buf, pkt_len, 1);
        }
        if (g_lo_count == 0) g_lo_head = 0;
    }
    return processed;
}
