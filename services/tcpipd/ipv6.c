#include "tcpipd_internal.h"

// ============================================================================
// IPv6 Addressing, Neighbor Discovery (NDP), ICMPv6, and Loopback (GAP-NET-01)
// ============================================================================

typedef struct {
    uint8_t  ip6[16];
    uint8_t  mac[ETH_ADDR_LEN];
    uint64_t timestamp;
    uint8_t  valid;
} NdpEntry;

typedef struct {
    uint8_t  used;
    uint8_t  next_hop[16];
    uint32_t len;
    uint8_t  pkt[FRAME_BUF_SIZE - sizeof(EthHeader)];
} NdpPendingPkt;

typedef struct {
    uint8_t  src_ip6[16];
    uint8_t  dst_ip6[16];
    uint8_t  next_hdr;
    uint16_t len;
    uint8_t  data[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv6Header)];
} LoopbackPkt6;

uint8_t  g_ip6_ll[16];
int      g_ip6_ll_valid = 0;
uint8_t  g_ip6_global[16];
int      g_ip6_global_valid = 0;
uint8_t  g_ip6_gateway[16];
int      g_ip6_gateway_valid = 0;
uint64_t g_ndp_pending_time = 0;
int      g_ndp_pending_active = 0;
uint64_t g_ip6_global_expire_ms = 0;

static uint8_t  g_ip6_ll_snm[16];
static uint8_t  g_ip6_global_snm[16];
static uint8_t  g_ip6_prefix[16];
static uint8_t  g_ip6_prefix_len = 0;

static NdpEntry      g_ndp_cache[NDP_CACHE_SIZE];
static int           g_ndp_mru_slot = -1;
static NdpPendingPkt g_ndp_pending[NDP_PENDING_PKTS];
static uint8_t       g_ndp_pending_ip[16];
static int           g_ndp_pending_count = 0;

static LoopbackPkt6  g_lo6_queue[LO_QUEUE_CAP];
static uint32_t      g_lo6_head = 0;
static uint32_t      g_lo6_count = 0;

static const uint8_t g_ip6_loopback[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
};
static const uint8_t g_ip6_all_nodes[16] = {
    0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
};
static const uint8_t g_ip6_all_routers[16] = {
    0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2
};

static int is_valid_unicast_mac(const uint8_t mac[ETH_ADDR_LEN]) {
    if ((mac[0] & 0x01U) != 0) return 0;
    uint8_t acc = 0;
    for (int i = 0; i < ETH_ADDR_LEN; i++) acc |= mac[i];
    return acc != 0;
}

static inline int ip6_eq(const uint8_t a[16], const uint8_t b[16]) {
    uint64_t a0, a1, b0, b1;
    memcpy(&a0, a, 8);
    memcpy(&a1, a + 8, 8);
    memcpy(&b0, b, 8);
    memcpy(&b1, b + 8, 8);
    return ((a0 ^ b0) | (a1 ^ b1)) == 0ULL;
}

int tcpip_ipv6_is_own_addr(const uint8_t addr[16]) {
    if (net_ipv6_is_loopback(addr)) return 1;
    if (g_ip6_ll_valid && ip6_eq(addr, g_ip6_ll)) return 1;
    if (g_ip6_global_valid && ip6_eq(addr, g_ip6_global)) return 1;
    return 0;
}

static int ip6_is_our_solicited_node(const uint8_t dst[16]) {
    if (g_ip6_ll_valid && ip6_eq(dst, g_ip6_ll_snm)) return 1;
    if (g_ip6_global_valid && ip6_eq(dst, g_ip6_global_snm)) return 1;
    return 0;
}

void tcpip_ipv6_select_src(const uint8_t dst_ip6[16], uint8_t src_out[16]) {
    if (net_ipv6_is_loopback(dst_ip6)) {
        memcpy(src_out, g_ip6_loopback, 16);
        return;
    }
    if (net_ipv6_is_link_local(dst_ip6) || net_ipv6_is_multicast(dst_ip6)) {
        if (g_ip6_ll_valid) {
            memcpy(src_out, g_ip6_ll, 16);
            return;
        }
    }
    if (g_ip6_global_valid) {
        memcpy(src_out, g_ip6_global, 16);
        return;
    }
    if (g_ip6_ll_valid) {
        memcpy(src_out, g_ip6_ll, 16);
        return;
    }
    memcpy(src_out, g_ip6_loopback, 16);
}

static void build_ipv6_header(Ipv6Header* ip6, const uint8_t src[16],
                              const uint8_t dst[16], uint8_t next_hdr,
                              uint8_t hop_limit, uint32_t payload_len) {
    ip6->ver_tc_fl = htonl(0x60000000U);
    ip6->payload_len = htons((uint16_t)payload_len);
    ip6->next_hdr = next_hdr;
    ip6->hop_limit = hop_limit ? hop_limit : 64U;
    memcpy(ip6->src, src, 16);
    memcpy(ip6->dst, dst, 16);
}

// ============================================================================
// NDP Neighbor Cache
// ============================================================================

static NdpEntry* ndp_find_valid(const uint8_t ip6[16]) {
    uint64_t now = tcpip_uptime_ms();
    if (g_ndp_mru_slot >= 0 && g_ndp_mru_slot < NDP_CACHE_SIZE) {
        NdpEntry* mru = &g_ndp_cache[g_ndp_mru_slot];
        if (mru->valid && ip6_eq(mru->ip6, ip6)) {
            if (now >= mru->timestamp && (now - mru->timestamp) > NDP_CACHE_TTL_MS) {
                mru->valid = 0;
                g_ndp_mru_slot = -1;
            } else {
                return mru;
            }
        }
    }
    for (int i = 0; i < NDP_CACHE_SIZE; i++) {
        if (!g_ndp_cache[i].valid) continue;
        if (now >= g_ndp_cache[i].timestamp
            && (now - g_ndp_cache[i].timestamp) > NDP_CACHE_TTL_MS) {
            g_ndp_cache[i].valid = 0;
            continue;
        }
        if (ip6_eq(g_ndp_cache[i].ip6, ip6)) {
            g_ndp_mru_slot = i;
            return &g_ndp_cache[i];
        }
    }
    return NULL;
}

static void ndp_cache_update(const uint8_t ip6[16], const uint8_t mac[ETH_ADDR_LEN]) {
    if (!is_valid_unicast_mac(mac)) return;
    if (net_ipv6_is_unspec(ip6) || net_ipv6_is_multicast(ip6)
        || net_ipv6_is_loopback(ip6) || tcpip_ipv6_is_own_addr(ip6)) {
        return;
    }
    uint64_t now = tcpip_uptime_ms();
    for (int i = 0; i < NDP_CACHE_SIZE; i++) {
        if (g_ndp_cache[i].valid && ip6_eq(g_ndp_cache[i].ip6, ip6)) {
            memcpy(g_ndp_cache[i].mac, mac, ETH_ADDR_LEN);
            g_ndp_cache[i].timestamp = now;
            g_ndp_mru_slot = i;
            return;
        }
    }
    int slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < NDP_CACHE_SIZE; i++) {
        if (!g_ndp_cache[i].valid) { slot = i; break; }
        if (now >= g_ndp_cache[i].timestamp
            && (now - g_ndp_cache[i].timestamp) > NDP_CACHE_TTL_MS) {
            g_ndp_cache[i].valid = 0;
            slot = i;
            break;
        }
        if (g_ndp_cache[i].timestamp < oldest) {
            oldest = g_ndp_cache[i].timestamp;
            slot = i;
        }
    }
    memcpy(g_ndp_cache[slot].ip6, ip6, 16);
    memcpy(g_ndp_cache[slot].mac, mac, ETH_ADDR_LEN);
    g_ndp_cache[slot].timestamp = now;
    g_ndp_cache[slot].valid = 1;
    g_ndp_mru_slot = slot;
}

static void ndp_flush_pending(const uint8_t ip6[16], const uint8_t mac[ETH_ADDR_LEN]) {
    for (int i = 0; i < NDP_PENDING_PKTS; i++) {
        if (g_ndp_pending[i].used && ip6_eq(g_ndp_pending[i].next_hop, ip6)) {
            (void)tcpip_eth_send(mac, ETH_TYPE_IPV6,
                                 g_ndp_pending[i].pkt, g_ndp_pending[i].len);
            g_ndp_pending[i].used = 0;
        }
    }
}

static void ndp_send_ns(const uint8_t target[16]) {
    if (!g_net_ready || !g_ip6_ll_valid) return;
    uint8_t dst_mcast[16];
    net_ipv6_make_solicited_node_mcast(target, dst_mcast);

    uint8_t ns[32];
    memset(ns, 0, sizeof(ns));
    ns[0] = ICMPV6_TYPE_NS;
    ns[1] = 0;
    memcpy(ns + 8, target, 16);
    // Option 1: Source Link-Layer Address (8 bytes)
    ns[24] = NET_NDP_OPT_SRC_LLADDR;
    ns[25] = 1;
    memcpy(ns + 26, g_mac, ETH_ADDR_LEN);

    uint16_t csum = net_ipv6_upper_checksum(g_ip6_ll, dst_mcast,
                                            IP_PROTO_ICMPV6, ns, sizeof(ns));
    ns[2] = (uint8_t)(csum >> 8);
    ns[3] = (uint8_t)(csum & 0xFFU);

    (void)tcpip_ipv6_send_from(g_ip6_ll, dst_mcast, IP_PROTO_ICMPV6, 255,
                               ns, sizeof(ns));
}

static void ndp_send_na(const uint8_t dst_ip6[16], const uint8_t dst_mac[ETH_ADDR_LEN],
                        const uint8_t target[16], int solicited) {
    if (!g_net_ready) return;
    uint8_t na[32];
    memset(na, 0, sizeof(na));
    na[0] = ICMPV6_TYPE_NA;
    na[1] = 0;
    // Flags: Solicited (0x40) | Override (0x20)
    na[4] = solicited ? 0x60U : 0x20U;
    memcpy(na + 8, target, 16);
    na[24] = NET_NDP_OPT_TGT_LLADDR;
    na[25] = 1;
    memcpy(na + 26, g_mac, ETH_ADDR_LEN);

    const uint8_t* src = g_ip6_ll_valid ? g_ip6_ll : target;
    uint16_t csum = net_ipv6_upper_checksum(src, dst_ip6,
                                            IP_PROTO_ICMPV6, na, sizeof(na));
    na[2] = (uint8_t)(csum >> 8);
    na[3] = (uint8_t)(csum & 0xFFU);

    uint8_t pkt[sizeof(Ipv6Header) + sizeof(na)];
    build_ipv6_header((Ipv6Header*)pkt, src, dst_ip6, IP_PROTO_ICMPV6, 255, sizeof(na));
    memcpy(pkt + sizeof(Ipv6Header), na, sizeof(na));
    (void)tcpip_eth_send(dst_mac, ETH_TYPE_IPV6, pkt, sizeof(pkt));
}

static void ndp_send_rs(void) {
    if (!g_net_ready || !g_ip6_ll_valid) return;
    uint8_t rs[16];
    memset(rs, 0, sizeof(rs));
    rs[0] = ICMPV6_TYPE_RS;
    rs[1] = 0;
    rs[8] = NET_NDP_OPT_SRC_LLADDR;
    rs[9] = 1;
    memcpy(rs + 10, g_mac, ETH_ADDR_LEN);

    uint16_t csum = net_ipv6_upper_checksum(g_ip6_ll, g_ip6_all_routers,
                                            IP_PROTO_ICMPV6, rs, sizeof(rs));
    rs[2] = (uint8_t)(csum >> 8);
    rs[3] = (uint8_t)(csum & 0xFFU);

    (void)tcpip_ipv6_send_from(g_ip6_ll, g_ip6_all_routers, IP_PROTO_ICMPV6, 255,
                               rs, sizeof(rs));
}

static const uint8_t* ndp_resolve(const uint8_t next_hop[16]) {
    NdpEntry* e = ndp_find_valid(next_hop);
    if (e) return e->mac;
    if (g_ndp_pending_active && ip6_eq(g_ndp_pending_ip, next_hop)
        && g_ndp_pending_count < 3) {
        return NULL;
    }
    memcpy(g_ndp_pending_ip, next_hop, 16);
    g_ndp_pending_active = 1;
    g_ndp_pending_count = 1;
    g_ndp_pending_time = tcpip_uptime_ms() + 200U;
    ndp_send_ns(next_hop);
    return NULL;
}

void tcpip_ndp_timer_tick(uint64_t now) {
    if (g_ip6_global_valid && g_ip6_global_expire_ms > 0
        && now >= g_ip6_global_expire_ms) {
        g_ip6_global_valid = 0;
        memset(g_ip6_global, 0, 16);
        memset(g_ip6_global_snm, 0, 16);
        g_ip6_global_expire_ms = 0;
    }
    if (!g_net_ready || !g_ndp_pending_active) return;
    if (now < g_ndp_pending_time) return;
    if (g_ndp_pending_count < 3) {
        g_ndp_pending_count++;
        g_ndp_pending_time = now + 200U;
        ndp_send_ns(g_ndp_pending_ip);
    } else {
        g_ndp_pending_active = 0;
        g_ndp_pending_count = 0;
        g_ndp_pending_time = 0;
        for (int i = 0; i < NDP_PENDING_PKTS; i++) {
            if (g_ndp_pending[i].used
                && ip6_eq(g_ndp_pending[i].next_hop, g_ndp_pending_ip)) {
                g_ndp_pending[i].used = 0;
            }
        }
    }
}

void tcpip_ipv6_init(void) {
    if (!g_net_ready) return;
    net_ipv6_make_link_local(g_mac, g_ip6_ll);
    net_ipv6_make_solicited_node_mcast(g_ip6_ll, g_ip6_ll_snm);
    g_ip6_ll_valid = 1;
    ndp_send_rs();
}

// ============================================================================
// IPv6 Direct Packet Transmission & Zero-Copy Loopback
// ============================================================================

static int ip6_on_link(const uint8_t dst[16]) {
    if (net_ipv6_is_link_local(dst)) return 1;
    if (g_ip6_global_valid && g_ip6_prefix_len == 64U
        && memcmp(dst, g_ip6_prefix, 8) == 0) {
        return 1;
    }
    return 0;
}

int tcpip_ipv6_tx_begin(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        uint8_t next_hdr, uint8_t hop_limit,
                        uint32_t payload_len, int is_data, TcpipTxBuf* tx) {
    if (!dst_ip6 || !tx) return -1;
    uint8_t eff_src[16];
    if (src_ip6 && !net_ipv6_is_unspec(src_ip6)) {
        memcpy(eff_src, src_ip6, 16);
    } else {
        tcpip_ipv6_select_src(dst_ip6, eff_src);
    }

    // Loopback ::1 or own address stays completely in-daemon (works headless too).
    if (tcpip_ipv6_is_own_addr(dst_ip6)) {
        uint32_t cap = is_data ? LO_QUEUE_DATA_CAP : LO_QUEUE_CAP;
        if (g_lo6_count >= cap || payload_len > sizeof(g_lo6_queue[0].data)) {
            return -1;
        }
        uint32_t slot = (g_lo6_head + g_lo6_count) & LO_QUEUE_MASK;
        memcpy(g_lo6_queue[slot].src_ip6, eff_src, 16);
        memcpy(g_lo6_queue[slot].dst_ip6, dst_ip6, 16);
        g_lo6_queue[slot].next_hdr = next_hdr;
        g_lo6_queue[slot].len = (uint16_t)payload_len;
        tx->payload = g_lo6_queue[slot].data;
        tx->aux_slot = (uint16_t)slot;
        tx->kind = TCPIP_TX_KIND_LOOPBACK;
        tx->is_loopback = 1;
        return 0;
    }

    if (!g_net_ready) return -1;
    if (payload_len > FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv6Header)) {
        return -1;
    }
    uint32_t pkt_len = (uint32_t)sizeof(Ipv6Header) + payload_len;

    uint8_t mcast_mac[ETH_ADDR_LEN];
    const uint8_t* dst_mac = NULL;
    uint8_t next_hop[16];

    if (net_ipv6_is_multicast(dst_ip6)) {
        net_ipv6_multicast_mac(dst_ip6, mcast_mac);
        dst_mac = mcast_mac;
    } else {
        if (ip6_on_link(dst_ip6)) {
            memcpy(next_hop, dst_ip6, 16);
        } else if (g_ip6_gateway_valid) {
            memcpy(next_hop, g_ip6_gateway, 16);
        } else {
            return -1;
        }
        dst_mac = ndp_resolve(next_hop);
    }

    if (!dst_mac) {
        for (int i = 0; i < NDP_PENDING_PKTS; i++) {
            if (!g_ndp_pending[i].used) {
                memcpy(g_ndp_pending[i].next_hop, next_hop, 16);
                g_ndp_pending[i].len = pkt_len;
                build_ipv6_header((Ipv6Header*)g_ndp_pending[i].pkt,
                                  eff_src, dst_ip6, next_hdr, hop_limit,
                                  payload_len);
                tx->payload = g_ndp_pending[i].pkt + sizeof(Ipv6Header);
                tx->aux_slot = (uint16_t)i;
                tx->kind = TCPIP_TX_KIND_PENDING;
                tx->is_loopback = 0;
                return 0;
            }
        }
        return -1;
    }

    uint32_t raw_total = (uint32_t)sizeof(EthHeader) + pkt_len;
    uint32_t total = raw_total < 64U ? 64U : raw_total;
    uint32_t slot = 0;
    uint8_t* frame = tcpip_net_tx_acquire(total, &slot);
    if (!frame) return -1;

    EthHeader* eth = (EthHeader*)frame;
    memcpy(eth->dst, dst_mac, ETH_ADDR_LEN);
    memcpy(eth->src, g_mac, ETH_ADDR_LEN);
    eth->type = htons(ETH_TYPE_IPV6);
    build_ipv6_header((Ipv6Header*)(frame + sizeof(EthHeader)),
                      eff_src, dst_ip6, next_hdr, hop_limit, payload_len);
    if (total > raw_total) {
        memset(frame + raw_total, 0, total - raw_total);
    }
    tx->payload = frame + sizeof(EthHeader) + sizeof(Ipv6Header);
    tx->ring_slot = slot;
    tx->frame_total = total;
    tx->raw_total = raw_total;
    tx->kind = TCPIP_TX_KIND_RING;
    tx->is_loopback = 0;
    return 0;
}

int tcpip_ipv6_tx_commit(TcpipTxBuf* tx) {
    if (!tx) return -1;
    if (tx->kind == TCPIP_TX_KIND_LOOPBACK) {
        g_lo6_count++;
        return 0;
    }
    if (tx->kind == TCPIP_TX_KIND_PENDING) {
        g_ndp_pending[tx->aux_slot].used = 1;
        return 0;
    }
    return tcpip_net_tx_commit(tx->ring_slot, tx->frame_total);
}

int tcpip_ipv6_send_from(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                         uint8_t next_hdr, uint8_t hop_limit,
                         const uint8_t* payload, uint32_t len) {
    if (!dst_ip6 || (!payload && len > 0)) return -1;
    TcpipTxBuf tx;
    if (tcpip_ipv6_tx_begin(src_ip6, dst_ip6, next_hdr, hop_limit, len, 0, &tx) < 0) {
        return -1;
    }
    if (len > 0) memcpy(tx.payload, payload, len);
    return tcpip_ipv6_tx_commit(&tx);
}

// ============================================================================
// ICMPv6 (Echo Request/Reply, NS/NA, RA/SLAAC)
// ============================================================================

static void icmpv6_send_echo_reply(const uint8_t dst_ip6[16],
                                   const uint8_t src_ip6[16],
                                   uint16_t id_be, uint16_t seq_be,
                                   const uint8_t* data, uint32_t data_len) {
    uint32_t max_data = 128U - 8U;
    if (data_len > max_data) data_len = max_data;
    uint32_t total = 8U + data_len;
    TcpipTxBuf tx;
    if (tcpip_ipv6_tx_begin(src_ip6, dst_ip6, IP_PROTO_ICMPV6, 64, total, 0, &tx) < 0) {
        return;
    }
    uint8_t* buf = tx.payload;
    buf[0] = ICMPV6_TYPE_ECHO_REPLY;
    buf[1] = 0;
    buf[2] = 0;
    buf[3] = 0;
    buf[4] = (uint8_t)(id_be & 0xFFU);
    buf[5] = (uint8_t)(id_be >> 8);
    buf[6] = (uint8_t)(seq_be & 0xFFU);
    buf[7] = (uint8_t)(seq_be >> 8);
    if (data_len > 0) memcpy(buf + 8, data, data_len);
    uint16_t csum = net_ipv6_upper_checksum(src_ip6, dst_ip6,
                                            IP_PROTO_ICMPV6, buf, total);
    buf[2] = (uint8_t)(csum >> 8);
    buf[3] = (uint8_t)(csum & 0xFFU);
    (void)tcpip_ipv6_tx_commit(&tx);
}

static void icmpv6_process(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           uint8_t hop_limit, const uint8_t* data, uint32_t len) {
    if (!data || len < 8U) return;
    if (net_ipv6_upper_checksum(src_ip6, dst_ip6, IP_PROTO_ICMPV6, data, len) != 0) {
        return;
    }

    uint8_t type = data[0];
    uint8_t code = data[1];

    if (type == ICMPV6_TYPE_ECHO_REQUEST && code == 0) {
        // Drop echo requests with multicast/unspecified source or multicast destination.
        if (net_ipv6_is_unspec(src_ip6) || net_ipv6_is_multicast(src_ip6)
            || net_ipv6_is_multicast(dst_ip6)) {
            return;
        }
        if (net_ipv6_is_loopback(src_ip6) && !net_ipv6_is_loopback(dst_ip6)) {
            return;
        }
        uint16_t id_be = (uint16_t)((uint16_t)data[4] | ((uint16_t)data[5] << 8));
        uint16_t seq_be = (uint16_t)((uint16_t)data[6] | ((uint16_t)data[7] << 8));
        icmpv6_send_echo_reply(src_ip6, dst_ip6, id_be, seq_be,
                               data + 8, len - 8U);
        return;
    }

    // RFC 4861: all NDP messages MUST have hop_limit == 255 and code == 0.
    if (hop_limit != 255U || code != 0) return;

    if (type == ICMPV6_TYPE_NS && len >= 24U) {
        const uint8_t* target = data + 8;
        if (net_ipv6_is_multicast(target)) return;
        int is_ours = (g_ip6_ll_valid && ip6_eq(target, g_ip6_ll))
                   || (g_ip6_global_valid && ip6_eq(target, g_ip6_global));
        if (!is_ours) return;

        uint8_t peer_mac[ETH_ADDR_LEN];
        int has_sllao = (len > 24U
            && net_ndp_find_lladdr_option(data + 24, len - 24U,
                                          NET_NDP_OPT_SRC_LLADDR, peer_mac) == 0);
        if (!net_ipv6_is_unspec(src_ip6)) {
            if (has_sllao && is_valid_unicast_mac(peer_mac)) {
                NdpEntry* existing = ndp_find_valid(src_ip6);
                if (!existing || memcmp(existing->mac, peer_mac, ETH_ADDR_LEN) == 0) {
                    ndp_cache_update(src_ip6, peer_mac);
                    ndp_flush_pending(src_ip6, peer_mac);
                    if (g_ndp_pending_active && ip6_eq(g_ndp_pending_ip, src_ip6)) {
                        g_ndp_pending_active = 0;
                        g_ndp_pending_count = 0;
                        g_ndp_pending_time = 0;
                    }
                }
                ndp_send_na(src_ip6, peer_mac, target, 1);
            }
        } else {
            // DAD probe from :: -> reply to all-nodes multicast ff02::1.
            uint8_t all_nodes_mac[ETH_ADDR_LEN];
            net_ipv6_multicast_mac(g_ip6_all_nodes, all_nodes_mac);
            ndp_send_na(g_ip6_all_nodes, all_nodes_mac, target, 0);
        }
        return;
    }

    if (type == ICMPV6_TYPE_NA && len >= 24U) {
        const uint8_t* target = data + 8;
        if (net_ipv6_is_multicast(target) || net_ipv6_is_unspec(target)
            || tcpip_ipv6_is_own_addr(target)) {
            return;
        }
        uint8_t target_mac[ETH_ADDR_LEN];
        if (len <= 24U
            || net_ndp_find_lladdr_option(data + 24, len - 24U,
                                          NET_NDP_OPT_TGT_LLADDR, target_mac) < 0) {
            return;
        }
        if (!is_valid_unicast_mac(target_mac)) return;
        int is_solicited = (g_ndp_pending_active && ip6_eq(g_ndp_pending_ip, target));
        NdpEntry* existing = ndp_find_valid(target);
        if (is_solicited) {
            ndp_cache_update(target, target_mac);
            ndp_flush_pending(target, target_mac);
            g_ndp_pending_active = 0;
            g_ndp_pending_count = 0;
            g_ndp_pending_time = 0;
        } else if (existing && memcmp(existing->mac, target_mac, ETH_ADDR_LEN) == 0) {
            existing->timestamp = tcpip_uptime_ms();
        }
        return;
    }

    if (type == ICMPV6_TYPE_RA && len >= 16U) {
        // RFC 4861: RA source MUST be a link-local address.
        if (!net_ipv6_is_link_local(src_ip6)) return;
        uint16_t router_lifetime = (uint16_t)(((uint16_t)data[6] << 8) | data[7]);
        if (router_lifetime > 0) {
            memcpy(g_ip6_gateway, src_ip6, 16);
            g_ip6_gateway_valid = 1;
        }
        if (len > 16U) {
            uint8_t router_mac[ETH_ADDR_LEN];
            if (net_ndp_find_lladdr_option(data + 16, len - 16U,
                                           NET_NDP_OPT_SRC_LLADDR, router_mac) == 0
                && is_valid_unicast_mac(router_mac)) {
                ndp_cache_update(src_ip6, router_mac);
                ndp_flush_pending(src_ip6, router_mac);
            }
            uint8_t prefix[16];
            uint8_t plen = 0;
            uint32_t valid_lt = 0;
            if (g_ip6_ll_valid
                && net_ndp_parse_ra_prefix(data + 16, len - 16U,
                                           prefix, &plen, &valid_lt) == 0
                && !net_ipv6_is_link_local(prefix)
                && !net_ipv6_is_multicast(prefix)
                && !net_ipv6_is_unspec(prefix)) {
                memcpy(g_ip6_prefix, prefix, 8);
                memset(g_ip6_prefix + 8, 0, 8);
                g_ip6_prefix_len = plen;
                memcpy(g_ip6_global, prefix, 8);
                memcpy(g_ip6_global + 8, g_ip6_ll + 8, 8);
                net_ipv6_make_solicited_node_mcast(g_ip6_global, g_ip6_global_snm);
                g_ip6_global_valid = 1;
                uint64_t lt_ms = (uint64_t)valid_lt * 1000ULL;
                if (lt_ms > 86400000ULL * 30ULL) lt_ms = 86400000ULL * 30ULL;
                g_ip6_global_expire_ms = tcpip_uptime_ms() + lt_ms;
            }
        }
    }
}

static void ipv6_deliver_payload(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                                 uint8_t next_hdr, uint8_t hop_limit,
                                 const uint8_t* payload, uint32_t payload_len,
                                 int trusted_loopback) {
    switch (next_hdr) {
    case IP_PROTO_ICMPV6:
        icmpv6_process(src_ip6, dst_ip6, hop_limit, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        tcpip_udp6_process_ex(src_ip6, dst_ip6, payload, payload_len, trusted_loopback);
        break;
    case IP_PROTO_TCP:
        tcpip_tcp6_process_ex(src_ip6, dst_ip6, payload, payload_len, trusted_loopback);
        break;
    default:
        break;
    }
}

void tcpip_ipv6_process(const uint8_t* data, uint32_t len) {
    if (!data || len < sizeof(Ipv6Header)) return;
    const Ipv6Header* ip6 = (const Ipv6Header*)data;
    if ((data[0] >> 4) != 6U) return;
    uint16_t payload_len = ntohs(ip6->payload_len);
    if ((uint32_t)sizeof(Ipv6Header) + (uint32_t)payload_len > len) return;

    // Martian filter: reject external NIC frames with ::1 src/dst or multicast src (SN-NET-02).
    if (net_ipv6_is_loopback(ip6->src) || net_ipv6_is_loopback(ip6->dst)
        || net_ipv6_is_multicast(ip6->src)) {
        return;
    }

    int accepted = tcpip_ipv6_is_own_addr(ip6->dst)
                || ip6_eq(ip6->dst, g_ip6_all_nodes)
                || ip6_is_our_solicited_node(ip6->dst);
    if (!accepted) return;

    ipv6_deliver_payload(ip6->src, ip6->dst, ip6->next_hdr, ip6->hop_limit,
                         data + sizeof(Ipv6Header), payload_len, 0);
}

int tcpip_drain_loopback6(void) {
    if (g_lo6_count == 0) return 0;
    int processed = 0;
    uint32_t budget = g_lo6_count;
    while (budget > 0 && g_lo6_count > 0) {
        uint32_t idx = g_lo6_head;
        LoopbackPkt6* slot = &g_lo6_queue[idx];
        budget--;
        processed = 1;
        if (g_lo6_count < LO_QUEUE_CAP) {
            ipv6_deliver_payload(slot->src_ip6, slot->dst_ip6, slot->next_hdr,
                                 64, slot->data, slot->len, 1);
            g_lo6_head = (g_lo6_head + 1U) & LO_QUEUE_MASK;
            g_lo6_count--;
        } else {
            uint8_t src_ip6[16], dst_ip6[16];
            memcpy(src_ip6, slot->src_ip6, 16);
            memcpy(dst_ip6, slot->dst_ip6, 16);
            uint8_t next_hdr = slot->next_hdr;
            uint16_t pkt_len = slot->len;
            uint8_t copy_buf[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv6Header)];
            if (pkt_len > 0) memcpy(copy_buf, slot->data, pkt_len);
            g_lo6_head = (g_lo6_head + 1U) & LO_QUEUE_MASK;
            g_lo6_count--;
            ipv6_deliver_payload(src_ip6, dst_ip6, next_hdr, 64,
                                 copy_buf, pkt_len, 1);
        }
        if (g_lo6_count == 0) g_lo6_head = 0;
    }
    return processed;
}
