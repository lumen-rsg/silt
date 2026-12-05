#include "tcpipd_internal.h"

int tcpip_eth_send(const uint8_t* dst_mac, uint16_t ethertype,
                    const uint8_t* payload, uint32_t len) {
    uint8_t frame[FRAME_BUF_SIZE];
    if (len + sizeof(EthHeader) > FRAME_BUF_SIZE) return -1;

    EthHeader* eth = (EthHeader*)frame;
    for (int i = 0; i < ETH_ADDR_LEN; i++) eth->dst[i] = dst_mac[i];
    for (int i = 0; i < ETH_ADDR_LEN; i++) eth->src[i] = g_mac[i];
    eth->type = htons(ethertype);
    memcpy(frame + sizeof(EthHeader), payload, len);

    uint32_t total = (uint32_t)sizeof(EthHeader) + len;
    if (total < 64U) {
        memset(frame + total, 0, 64U - total);
        total = 64U;
    }
    return tcpip_net_send(frame, total);
}

void tcpip_arp_send_request(uint32_t target_ip) {
    uint8_t broadcast[ETH_ADDR_LEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    ArpPacket arp;
    arp.hardware_type = htons(1);
    arp.protocol_type = htons(ETH_TYPE_IPV4);
    arp.hardware_len = ETH_ADDR_LEN;
    arp.protocol_len = 4;
    arp.operation = htons(1);
    memcpy(arp.sender_mac, g_mac, ETH_ADDR_LEN);
    arp.sender_ip = htonl(g_ip);
    memset(arp.target_mac, 0, ETH_ADDR_LEN);
    arp.target_ip = htonl(target_ip);
    (void)tcpip_eth_send(broadcast, ETH_TYPE_ARP, (const uint8_t*)&arp, sizeof(ArpPacket));
}

static void arp_send_reply(uint32_t target_ip, const uint8_t* target_mac) {
    ArpPacket arp;
    arp.hardware_type = htons(1);
    arp.protocol_type = htons(ETH_TYPE_IPV4);
    arp.hardware_len = ETH_ADDR_LEN;
    arp.protocol_len = 4;
    arp.operation = htons(2);
    memcpy(arp.sender_mac, g_mac, ETH_ADDR_LEN);
    arp.sender_ip = htonl(g_ip);
    memcpy(arp.target_mac, target_mac, ETH_ADDR_LEN);
    arp.target_ip = htonl(target_ip);
    (void)tcpip_eth_send(target_mac, ETH_TYPE_ARP, (const uint8_t*)&arp, sizeof(ArpPacket));
}

void tcpip_arp_cache_update(uint32_t ip, const uint8_t* mac) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(g_arp_cache[i].mac, mac, ETH_ADDR_LEN);
            g_arp_cache[i].timestamp = tcpip_uptime_ms();
            return;
        }
    }
    int slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_arp_cache[i].valid) { slot = i; break; }
        if (g_arp_cache[i].timestamp < oldest) {
            oldest = g_arp_cache[i].timestamp;
            slot = i;
        }
    }
    g_arp_cache[slot].ip = ip;
    memcpy(g_arp_cache[slot].mac, mac, ETH_ADDR_LEN);
    g_arp_cache[slot].timestamp = tcpip_uptime_ms();
    g_arp_cache[slot].valid = 1;
}

static const uint8_t* arp_lookup(uint32_t ip) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            return g_arp_cache[i].mac;
        }
    }
    return NULL;
}

const uint8_t* tcpip_arp_resolve(uint32_t ip) {
    const uint8_t* mac = arp_lookup(ip);
    if (mac) return mac;
    if (g_arp_pending_ip == ip && g_arp_pending_count < 3) return NULL;
    g_arp_pending_ip = ip;
    g_arp_pending_count = 1;
    g_arp_pending_time = tcpip_uptime_ms() + 200U;
    tcpip_arp_send_request(ip);
    return NULL;
}

static void arp_flush_pending(uint32_t ip, const uint8_t* mac) {
    for (int i = 0; i < ARP_PENDING_PKTS; i++) {
        if (g_arp_pending[i].used && g_arp_pending[i].route_ip == ip) {
            (void)tcpip_eth_send(mac, ETH_TYPE_IPV4, g_arp_pending[i].pkt, g_arp_pending[i].len);
            g_arp_pending[i].used = 0;
        }
    }
}

void tcpip_arp_process(const uint8_t* data, uint32_t len) {
    if (len < sizeof(ArpPacket)) return;
    const ArpPacket* arp = (const ArpPacket*)data;
    uint16_t op = ntohs(arp->operation);
    uint32_t sender_ip = ntohl(arp->sender_ip);
    uint32_t target_ip = ntohl(arp->target_ip);

    if (sender_ip != 0) {
        tcpip_arp_cache_update(sender_ip, arp->sender_mac);
        arp_flush_pending(sender_ip, arp->sender_mac);
    }
    if (g_arp_pending_ip == sender_ip) {
        g_arp_pending_ip = 0;
        g_arp_pending_count = 0;
    }
    if (op == 1 && target_ip == g_ip) {
        arp_send_reply(sender_ip, arp->sender_mac);
    }
}

