#include "tcpipd_internal.h"

static int g_arp_mru_slot = -1;

static int is_valid_unicast_mac(const uint8_t mac[ETH_ADDR_LEN]) {
    // Reject multicast and broadcast MACs (bit 0 of first octet set).
    if ((mac[0] & 0x01U) != 0) return 0;
    uint8_t acc = 0;
    for (int i = 0; i < ETH_ADDR_LEN; i++) acc |= mac[i];
    return acc != 0;
}

int tcpip_eth_send(const uint8_t* dst_mac, uint16_t ethertype,
                   const uint8_t* payload, uint32_t len) {
    if (!dst_mac || !payload || len > FRAME_BUF_SIZE - sizeof(EthHeader)) {
        return -1;
    }
    uint32_t raw_total = (uint32_t)sizeof(EthHeader) + len;
    uint32_t total = raw_total < 64U ? 64U : raw_total;
    uint32_t slot = 0;
    uint8_t* frame = tcpip_net_tx_acquire(total, &slot);
    if (!frame) return -1;

    EthHeader* eth = (EthHeader*)frame;
    memcpy(eth->dst, dst_mac, ETH_ADDR_LEN);
    memcpy(eth->src, g_mac, ETH_ADDR_LEN);
    eth->type = htons(ethertype);
    memcpy(frame + sizeof(EthHeader), payload, len);
    if (total > raw_total) {
        memset(frame + raw_total, 0, total - raw_total);
    }
    return tcpip_net_tx_commit(slot, total);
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
    if (!mac || !is_valid_unicast_ip(ip) || !is_valid_unicast_mac(mac)) return;
    if (g_ip != 0 && ip == g_ip) return;

    uint64_t now = tcpip_uptime_ms();
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(g_arp_cache[i].mac, mac, ETH_ADDR_LEN);
            g_arp_cache[i].timestamp = now;
            g_arp_mru_slot = i;
            return;
        }
    }
    int slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_arp_cache[i].valid) { slot = i; break; }
        if (now >= g_arp_cache[i].timestamp
            && (now - g_arp_cache[i].timestamp) > ARP_CACHE_TTL_MS) {
            g_arp_cache[i].valid = 0;
            slot = i;
            break;
        }
        if (g_arp_cache[i].timestamp < oldest) {
            oldest = g_arp_cache[i].timestamp;
            slot = i;
        }
    }
    g_arp_cache[slot].ip = ip;
    memcpy(g_arp_cache[slot].mac, mac, ETH_ADDR_LEN);
    g_arp_cache[slot].timestamp = now;
    g_arp_cache[slot].valid = 1;
    g_arp_mru_slot = slot;
}

static ArpEntry* arp_find_valid_entry(uint32_t ip) {
    uint64_t now = tcpip_uptime_ms();
    if (g_arp_mru_slot >= 0 && g_arp_mru_slot < ARP_CACHE_SIZE) {
        ArpEntry* mru = &g_arp_cache[g_arp_mru_slot];
        if (mru->valid && mru->ip == ip) {
            if (now >= mru->timestamp && (now - mru->timestamp) > ARP_CACHE_TTL_MS) {
                mru->valid = 0;
                g_arp_mru_slot = -1;
            } else {
                return mru;
            }
        }
    }
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_arp_cache[i].valid) continue;
        if (now >= g_arp_cache[i].timestamp
            && (now - g_arp_cache[i].timestamp) > ARP_CACHE_TTL_MS) {
            g_arp_cache[i].valid = 0;
            continue;
        }
        if (g_arp_cache[i].ip == ip) {
            g_arp_mru_slot = i;
            return &g_arp_cache[i];
        }
    }
    return NULL;
}

static const uint8_t* arp_lookup(uint32_t ip) {
    ArpEntry* e = arp_find_valid_entry(ip);
    return e ? e->mac : NULL;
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

void tcpip_arp_clear_pending_for(uint32_t route_ip) {
    for (int i = 0; i < ARP_PENDING_PKTS; i++) {
        if (g_arp_pending[i].used && g_arp_pending[i].route_ip == route_ip) {
            g_arp_pending[i].used = 0;
        }
    }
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
    if (!data || len < sizeof(ArpPacket)) return;
    const ArpPacket* arp = (const ArpPacket*)data;

    // Validate ARP header fields (SN-NET-05).
    if (ntohs(arp->hardware_type) != 1U
        || ntohs(arp->protocol_type) != ETH_TYPE_IPV4
        || arp->hardware_len != ETH_ADDR_LEN
        || arp->protocol_len != 4U) {
        return;
    }

    uint16_t op = ntohs(arp->operation);
    if (op != 1U && op != 2U) return;

    uint32_t sender_ip = ntohl(arp->sender_ip);
    uint32_t target_ip = ntohl(arp->target_ip);

    // Reject broadcast/multicast/zero MACs, invalid sender IPs, and own IP spoofing.
    if (!is_valid_unicast_mac(arp->sender_mac)) return;
    if (!is_valid_unicast_ip(sender_ip)) return;
    if (g_ip != 0 && sender_ip == g_ip) return;
    if (g_ip != 0 && g_subnet_mask != 0
        && (sender_ip & g_subnet_mask) != (g_ip & g_subnet_mask)) {
        return;
    }

    int is_solicited_reply = (op == 2U && g_arp_pending_ip == sender_ip);
    ArpEntry* existing = arp_find_valid_entry(sender_ip);

    if (op == 2U) {
        // Accept ARP reply only if we solicited it, or if addressed directly
        // to us and not conflicting with a live cached MAC.
        int directed_to_us = (g_ip != 0 && target_ip == g_ip
                              && memcmp(arp->target_mac, g_mac, ETH_ADDR_LEN) == 0);
        if (is_solicited_reply) {
            tcpip_arp_cache_update(sender_ip, arp->sender_mac);
            arp_flush_pending(sender_ip, arp->sender_mac);
            g_arp_pending_ip = 0;
            g_arp_pending_count = 0;
        } else if (directed_to_us && existing != NULL
                   && memcmp(existing->mac, arp->sender_mac, ETH_ADDR_LEN) == 0) {
            existing->timestamp = tcpip_uptime_ms();
        }
        return;
    }

    // op == 1 (ARP Request): only act on requests targeting our IP, and never
    // overwrite a live cached entry with a different MAC from an unsolicited request.
    if (g_ip != 0 && target_ip == g_ip) {
        if (!existing || memcmp(existing->mac, arp->sender_mac, ETH_ADDR_LEN) == 0) {
            tcpip_arp_cache_update(sender_ip, arp->sender_mac);
            arp_flush_pending(sender_ip, arp->sender_mac);
            if (g_arp_pending_ip == sender_ip) {
                g_arp_pending_ip = 0;
                g_arp_pending_count = 0;
            }
        }
        arp_send_reply(sender_ip, arp->sender_mac);
    }
}
