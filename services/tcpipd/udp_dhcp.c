#include "tcpipd_internal.h"

static int g_udp_free_head = -1;

void tcpip_udp_pool_init(void) {
    for (int i = 0; i < MAX_UDP_PACKETS; i++) {
        g_udp_pool[i].used = 0;
        g_udp_pool[i].next = (i + 1 < MAX_UDP_PACKETS) ? (i + 1) : -1;
    }
    g_udp_free_head = 0;
}

static int udp_slot_alloc(void) {
    if (g_udp_free_head < 0) return -1;
    int idx = g_udp_free_head;
    g_udp_free_head = g_udp_pool[idx].next;
    g_udp_pool[idx].used = 1;
    g_udp_pool[idx].next = -1;
    return idx;
}

void tcpip_udp_slot_free(int slot_idx) {
    if (slot_idx < 0 || slot_idx >= MAX_UDP_PACKETS) return;
    g_udp_pool[slot_idx].used = 0;
    g_udp_pool[slot_idx].next = g_udp_free_head;
    g_udp_free_head = slot_idx;
}

static uint16_t udp_checksum(uint32_t src_ip, uint32_t dst_ip,
                             const uint8_t* udp_hdr, uint32_t udp_len) {
    uint8_t pseudo[12];
    uint32_t sip = htonl(src_ip);
    uint32_t dip = htonl(dst_ip);
    memcpy(pseudo + 0, &sip, 4);
    memcpy(pseudo + 4, &dip, 4);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_UDP;
    pseudo[10] = (uint8_t)((udp_len >> 8) & 0xFFU);
    pseudo[11] = (uint8_t)(udp_len & 0xFFU);
    uint64_t acc = net_csum_accum_raw(pseudo, 12)
                 + net_csum_accum_raw(udp_hdr, udp_len);
    return net_csum_fold(acc);
}

int tcpip_udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                          uint16_t dst_port, const uint8_t* data,
                          uint32_t data_len) {
    if (data_len > UDP_MAX_IPV4_PAYLOAD) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t udp_len = (uint32_t)sizeof(UdpHeader) + data_len;
    uint32_t eff_src = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
    TcpipTxBuf tx;
    if (tcpip_ipv4_tx_begin(eff_src, dst_ip, IP_PROTO_UDP, udp_len, 0, &tx) < 0) {
        return NEVA_STATUS_IO;
    }

    UdpHeader* udp = (UdpHeader*)tx.payload;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)udp_len);
    udp->checksum = 0;
    if (data_len > 0 && data) memcpy(tx.payload + sizeof(UdpHeader), data, data_len);

    // Skip redundant checksum on trusted in-daemon loopback (SILT-H29).
    if (!tx.is_loopback) {
        uint16_t csum = udp_checksum(eff_src, dst_ip, tx.payload, udp_len);
        if (csum == 0) csum = 0xFFFFU;
        udp->checksum = htons(csum);
    }

    return tcpip_ipv4_tx_commit(&tx) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
}

int tcpip_udp6_send_packet(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           uint16_t src_port, uint16_t dst_port,
                           const uint8_t* data, uint32_t data_len) {
    if (!dst_ip6 || data_len > UDP_MAX_IPV6_PAYLOAD) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t udp_len = (uint32_t)sizeof(UdpHeader) + data_len;
    uint8_t eff_src[16];
    if (src_ip6 && !net_ipv6_is_unspec(src_ip6)) {
        memcpy(eff_src, src_ip6, 16);
    } else {
        tcpip_ipv6_select_src(dst_ip6, eff_src);
    }
    TcpipTxBuf tx;
    if (tcpip_ipv6_tx_begin(eff_src, dst_ip6, IP_PROTO_UDP, 64, udp_len, 0, &tx) < 0) {
        return NEVA_STATUS_IO;
    }

    UdpHeader* udp = (UdpHeader*)tx.payload;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)udp_len);
    udp->checksum = 0;
    if (data_len > 0 && data) memcpy(tx.payload + sizeof(UdpHeader), data, data_len);

    if (!tx.is_loopback) {
        uint16_t csum = net_ipv6_upper_checksum(eff_src, dst_ip6, IP_PROTO_UDP,
                                                tx.payload, udp_len);
        if (csum == 0) csum = 0xFFFFU;
        udp->checksum = htons(csum);
    }

    return tcpip_ipv6_tx_commit(&tx) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
}

static Socket* udp_find_socket(uint32_t dst_ip, uint16_t dst_port) {
    Socket* fallback = NULL;
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_DGRAM || s->local_port != dst_port) {
                continue;
            }
            if (s->family != TCPIP_AF_INET6) {
                if (s->local_ip == dst_ip) return s;
                if (s->local_ip == 0 && !fallback) fallback = s;
            } else if (!s->v6only) {
                uint32_t mapped = 0;
                if (net_ipv6_is_v4mapped(s->local_ip6, &mapped) && mapped == dst_ip) {
                    return s;
                }
                if (net_ipv6_is_unspec(s->local_ip6) && !fallback) fallback = s;
            }
        }
    }
    return fallback;
}

static Socket* udp_find_socket6(const uint8_t dst_ip6[16], uint16_t dst_port) {
    Socket* fallback = NULL;
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_DGRAM || s->family != TCPIP_AF_INET6
                || s->local_port != dst_port) {
                continue;
            }
            if (memcmp(s->local_ip6, dst_ip6, 16) == 0) return s;
            if (net_ipv6_is_unspec(s->local_ip6) && !fallback) fallback = s;
        }
    }
    return fallback;
}

static void udp_enqueue_packet(Socket* s, int is_v6, uint32_t src_ip,
                               const uint8_t src_ip6[16], uint16_t src_port,
                               const uint8_t* payload, uint32_t payload_len) {
    if (!s) return;
    // Enforce per-socket UDP queue cap so one socket cannot starve the global pool (SN-NET-07).
    if (s->udp_count >= MAX_UDP_PER_SOCKET) return;

    int slot_idx = udp_slot_alloc();
    if (slot_idx < 0) return;

    UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
    pkt->is_v6 = (uint8_t)(is_v6 ? 1 : 0);
    pkt->src_ip = src_ip;
    if (is_v6 && src_ip6) {
        memcpy(pkt->src_ip6, src_ip6, 16);
    } else {
        net_ipv6_from_v4mapped(src_ip, pkt->src_ip6);
    }
    pkt->src_port = src_port;
    pkt->len = (uint16_t)payload_len;
    pkt->next = -1;
    if (payload_len > 0) memcpy(pkt->data, payload, payload_len);

    if (s->udp_tail >= 0) g_udp_pool[s->udp_tail].next = slot_idx;
    else s->udp_head = slot_idx;
    s->udp_tail = slot_idx;
    s->udp_count++;
    tcpip_notify_socket(s);
}

void tcpip_udp_process_ex(uint32_t src_ip, uint32_t dst_ip,
                          const uint8_t* data, uint32_t len,
                          int trusted_loopback) {
    if (!data || len < sizeof(UdpHeader)) return;
    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t udp_len = ntohs(udp->length);

    if (udp_len < sizeof(UdpHeader) || udp_len > len) return;

    // Verify inbound non-zero UDP checksum on external frames (SN-NET-02).
    if (!trusted_loopback && udp->checksum != 0
        && udp_checksum(src_ip, dst_ip, data, udp_len) != 0) {
        return;
    }

    uint32_t payload_off = (uint32_t)sizeof(UdpHeader);
    uint32_t payload_len = (uint32_t)udp_len - payload_off;

    // Dispatch DHCP replies (including T1/T2 renewal & rebind) after checksum validation.
    if (!trusted_loopback && src_port == 67U && dst_port == 68U
        && g_dhcp_state != DHCP_STATE_INIT) {
        tcpip_dhcp_process(data + payload_off, payload_len);
        return;
    }

    // Reject non-DHCP packets admitted only for DHCP bootstrap.
    if (dst_ip != g_ip && dst_ip != 0xFFFFFFFFU && !is_loopback_ip(dst_ip)) {
        return;
    }

    if (payload_len > UDP_PAYLOAD_MAX) payload_len = UDP_PAYLOAD_MAX;

    Socket* s = udp_find_socket(dst_ip, dst_port);
    udp_enqueue_packet(s, 0, src_ip, NULL, src_port, data + payload_off, payload_len);
}

void tcpip_udp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len) {
    tcpip_udp_process_ex(src_ip, dst_ip, data, len, 0);
}

void tcpip_udp6_process_ex(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           const uint8_t* data, uint32_t len,
                           int trusted_loopback) {
    if (!data || len < sizeof(UdpHeader)) return;
    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t udp_len = ntohs(udp->length);

    if (udp_len < sizeof(UdpHeader) || udp_len > len) return;

    // RFC 2460 / RFC 8200: external UDPv6 checksum MUST be non-zero and valid (SN-NET-02).
    if (!trusted_loopback
        && (udp->checksum == 0
            || net_ipv6_upper_checksum(src_ip6, dst_ip6, IP_PROTO_UDP,
                                       data, udp_len) != 0)) {
        return;
    }

    uint32_t payload_off = (uint32_t)sizeof(UdpHeader);
    uint32_t payload_len = (uint32_t)udp_len - payload_off;
    if (payload_len > UDP_PAYLOAD_MAX) payload_len = UDP_PAYLOAD_MAX;

    Socket* s = udp_find_socket6(dst_ip6, dst_port);
    udp_enqueue_packet(s, 1, 0, src_ip6, src_port, data + payload_off, payload_len);
}

void tcpip_udp6_process(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        const uint8_t* data, uint32_t len) {
    tcpip_udp6_process_ex(src_ip6, dst_ip6, data, len, 0);
}

// ============================================================================
// DHCP Client with RFC 2131 T1/T2 Lease Renewal & DHCPNAK Rebind (SN-NET-06, GAP-NET-05)
// ============================================================================

uint32_t g_dhcp_server_ip;
uint32_t g_dhcp_offered_ip;
uint64_t g_dhcp_t1_time;
uint64_t g_dhcp_t2_time;
uint64_t g_dhcp_expire_time;

typedef struct {
    int      has_subnet;
    uint32_t subnet_mask;
    int      has_gateway;
    uint32_t gateway_ip;
    int      has_dns;
    uint32_t dns_ip;
    int      has_server_id;
    uint32_t server_id;
    int      has_lease_time;
    uint32_t lease_time_s;
    int      has_t1;
    uint32_t t1_s;
    int      has_t2;
    uint32_t t2_s;
} DhcpOptions;

static uint32_t read_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

static void write_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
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
        } else if (opt == 51 && olen == 4) {
            opts->has_lease_time = 1;
            opts->lease_time_s = read_be32(data + pos);
        } else if (opt == 54 && olen == 4) {
            opts->has_server_id = 1;
            opts->server_id = read_be32(data + pos);
        } else if (opt == 58 && olen == 4) {
            opts->has_t1 = 1;
            opts->t1_s = read_be32(data + pos);
        } else if (opt == 59 && olen == 4) {
            opts->has_t2 = 1;
            opts->t2_s = read_be32(data + pos);
        }
        pos += olen;
    }
}

static void dhcp_send_packet(uint8_t msg_type, uint32_t ciaddr,
                             uint32_t requested_ip, uint32_t dst_ip,
                             int include_server_id) {
    uint8_t pkt[300];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 1;
    pkt[1] = 1;
    pkt[2] = 6;
    write_be32(pkt + 4, g_dhcp_xid);
    if (dst_ip == 0xFFFFFFFFU) {
        pkt[10] = 0x80; // Broadcast flag
    }
    if (ciaddr != 0) {
        write_be32(pkt + 12, ciaddr);
    }
    memcpy(pkt + 28, g_mac, ETH_ADDR_LEN);
    pkt[236] = 0x63;
    pkt[237] = 0x82;
    pkt[238] = 0x53;
    pkt[239] = 0x63;

    int opt = 240;
    pkt[opt++] = 53;
    pkt[opt++] = 1;
    pkt[opt++] = msg_type;
    if (msg_type == DHCPREQUEST && requested_ip != 0) {
        pkt[opt++] = 50;
        pkt[opt++] = 4;
        write_be32(pkt + opt, requested_ip);
        opt += 4;
    }
    if (msg_type == DHCPREQUEST && include_server_id && g_dhcp_server_ip != 0) {
        pkt[opt++] = 54;
        pkt[opt++] = 4;
        write_be32(pkt + opt, g_dhcp_server_ip);
        opt += 4;
    }
    pkt[opt++] = 255;
    (void)tcpip_udp_send_packet(dst_ip, 68, 67, pkt, sizeof(pkt));
}

void tcpip_dhcp_build_packet(uint8_t msg_type, uint32_t requested_ip) {
    dhcp_send_packet(msg_type, 0, requested_ip, 0xFFFFFFFFU, 1);
}

static void dhcp_log_ip(const char* prefix, uint32_t ip_val) {
    char ip[16];
    size_t pos = 0;
    for (int shift = 24; shift >= 0; shift -= 8) {
        uint32_t oct = (ip_val >> (uint32_t)shift) & 0xFFU;
        char num[8];
        int_to_str_buf(oct, num, (int)sizeof(num));
        for (size_t i = 0; num[i] && pos + 1U < sizeof(ip); i++) {
            ip[pos++] = num[i];
        }
        if (shift > 0 && pos + 1U < sizeof(ip)) ip[pos++] = '.';
    }
    ip[pos] = '\0';
    neva_log_kv(NEVA_LOG_OK, prefix, ip);
}

static void dhcp_schedule_lease(const DhcpOptions* opts, uint64_t now) {
    uint32_t lease_s = opts->has_lease_time ? opts->lease_time_s : 3600U;
    if (lease_s < 60U) lease_s = 60U;
    if (lease_s > 86400U * 30U) lease_s = 86400U * 30U;

    uint32_t t1_s = (opts->has_t1 && opts->t1_s > 0 && opts->t1_s < lease_s)
        ? opts->t1_s : (lease_s / 2U);
    uint32_t t2_s = (opts->has_t2 && opts->t2_s > t1_s && opts->t2_s < lease_s)
        ? opts->t2_s : (lease_s - (lease_s / 8U));
    if (t2_s <= t1_s) t2_s = lease_s;

    g_dhcp_t1_time = now + (uint64_t)t1_s * 1000ULL;
    g_dhcp_t2_time = now + (uint64_t)t2_s * 1000ULL;
    g_dhcp_expire_time = now + (uint64_t)lease_s * 1000ULL;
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

    uint8_t msg_type = 0;
    if (net_dhcp_message_type(data, len, &msg_type) < 0) return;

    DhcpOptions opts;
    dhcp_parse_options(data, len, &opts);

    if (msg_type == DHCPNAK
        && (g_dhcp_state == DHCP_STATE_REQUESTING
            || g_dhcp_state == DHCP_STATE_RENEWING
            || g_dhcp_state == DHCP_STATE_REBINDING)) {
        // RFC 2131: On DHCPNAK during REQUESTING/RENEWING/REBINDING, drop lease & re-discover.
        if (g_dhcp_server_ip != 0 && opts.has_server_id
            && opts.server_id != g_dhcp_server_ip
            && g_dhcp_state != DHCP_STATE_REBINDING) {
            return;
        }
        neva_log_warn("tcpipd: DHCPNAK received, restarting lease");
        g_ip = 0;
        g_dhcp_t1_time = 0;
        g_dhcp_t2_time = 0;
        g_dhcp_expire_time = 0;
        tcpip_dhcp_start();
        return;
    }

    uint32_t offered_ip = read_be32(data + 16);
    if (!is_valid_unicast_ip(offered_ip)) return;

    if (msg_type == DHCPOFFER && g_dhcp_state == DHCP_STATE_SELECTING) {
        // Record selected server and offered IP without mutating live network config yet.
        if (!opts.has_server_id || !is_valid_unicast_ip(opts.server_id)) return;
        g_dhcp_server_ip = opts.server_id;
        g_dhcp_offered_ip = offered_ip;
        tcpip_dhcp_build_packet(DHCPREQUEST, offered_ip);
        g_dhcp_state = DHCP_STATE_REQUESTING;
        g_dhcp_retries = 0;
        g_dhcp_retry_time = tcpip_uptime_ms() + DHCP_RETRY_MS;
    } else if (msg_type == DHCPACK
               && (g_dhcp_state == DHCP_STATE_REQUESTING
                   || g_dhcp_state == DHCP_STATE_RENEWING
                   || g_dhcp_state == DHCP_STATE_REBINDING)) {
        int was_renewal = (g_dhcp_state == DHCP_STATE_RENEWING
                           || g_dhcp_state == DHCP_STATE_REBINDING);
        if (g_dhcp_state != DHCP_STATE_REBINDING && g_dhcp_server_ip != 0
            && (!opts.has_server_id || opts.server_id != g_dhcp_server_ip)) {
            return;
        }
        if (g_dhcp_state == DHCP_STATE_REQUESTING
            && g_dhcp_offered_ip != 0 && offered_ip != g_dhcp_offered_ip) {
            return;
        }
        if (opts.has_server_id && is_valid_unicast_ip(opts.server_id)) {
            g_dhcp_server_ip = opts.server_id;
        }

        g_ip = offered_ip;
        g_dhcp_offered_ip = offered_ip;
        if (opts.has_subnet && opts.subnet_mask != 0U) {
            g_subnet_mask = opts.subnet_mask;
        }
        if (opts.has_gateway && is_valid_unicast_ip(opts.gateway_ip)) {
            g_gateway_ip = opts.gateway_ip;
        }
        if (opts.has_dns && is_valid_unicast_ip(opts.dns_ip)) {
            g_dns_ip = opts.dns_ip;
        }
        uint64_t now = tcpip_uptime_ms();
        g_dhcp_state = DHCP_STATE_BOUND;
        g_dhcp_retries = 0;
        g_dhcp_retry_time = 0;
        dhcp_schedule_lease(&opts, now);
        dhcp_log_ip(was_renewal ? "tcpipd: DHCP renewed, ip=" : "tcpipd: DHCP bound, ip=", g_ip);
    }
}

static uint64_t dhcp_retry_delay_ms(int retries) {
    // RFC 2131 exponential backoff starting at 500 ms and capping at 60 s so
    // late link-up / delayed DHCP servers still acquire a lease indefinitely.
    uint32_t shift = retries > 7 ? 7U : (retries > 0 ? (uint32_t)retries : 0U);
    uint64_t delay = (uint64_t)DHCP_RETRY_MS << shift;
    if (delay > DHCP_RETRY_MAX_MS) delay = DHCP_RETRY_MAX_MS;
    return delay;
}

void tcpip_dhcp_timer_tick(uint64_t now) {
    if (!g_net_ready || g_dhcp_state == DHCP_STATE_INIT) return;

    if (g_dhcp_state == DHCP_STATE_SELECTING || g_dhcp_state == DHCP_STATE_REQUESTING) {
        if (g_dhcp_retry_time > 0 && now >= g_dhcp_retry_time) {
            if (g_dhcp_state == DHCP_STATE_REQUESTING && g_dhcp_offered_ip != 0
                && g_dhcp_retries < DHCP_REQUEST_MAX_RETRIES) {
                g_dhcp_retries++;
                g_dhcp_retry_time = now + dhcp_retry_delay_ms(g_dhcp_retries);
                tcpip_dhcp_build_packet(DHCPREQUEST, g_dhcp_offered_ip);
            } else if (g_dhcp_state == DHCP_STATE_REQUESTING) {
                // Server did not ACK our offer request: restart discover with fresh XID.
                g_dhcp_xid = tcpip_random_u32();
                if (g_dhcp_xid == 0) g_dhcp_xid = 0x53494C54U;
                g_dhcp_server_ip = 0;
                g_dhcp_offered_ip = 0;
                g_dhcp_state = DHCP_STATE_SELECTING;
                g_dhcp_retries = 0;
                g_dhcp_retry_time = now + DHCP_RETRY_MS;
                tcpip_dhcp_build_packet(DHCPDISCOVER, 0);
            } else {
                // Continue periodic DHCPDISCOVER retries indefinitely with capped backoff.
                if (g_dhcp_retries < 16) g_dhcp_retries++;
                g_dhcp_retry_time = now + dhcp_retry_delay_ms(g_dhcp_retries);
                tcpip_dhcp_build_packet(DHCPDISCOVER, 0);
            }
        }
        return;
    }

    if (g_dhcp_state == DHCP_STATE_BOUND) {
        if (g_dhcp_t1_time > 0 && now >= g_dhcp_t1_time) {
            // Enter RENEWING: new unpredictable XID, unicast DHCPREQUEST to lease server.
            g_dhcp_xid = tcpip_random_u32();
            if (g_dhcp_xid == 0) g_dhcp_xid = 0x53494C55U;
            g_dhcp_state = DHCP_STATE_RENEWING;
            g_dhcp_retries = 0;
            uint32_t dst = is_valid_unicast_ip(g_dhcp_server_ip)
                ? g_dhcp_server_ip : 0xFFFFFFFFU;
            dhcp_send_packet(DHCPREQUEST, g_ip, 0, dst, 0);
            uint64_t rem = g_dhcp_t2_time > now ? (g_dhcp_t2_time - now) : 0;
            uint64_t step = rem / 2U;
            if (step < 5000U) step = 5000U;
            if (step > 60000U) step = 60000U;
            g_dhcp_retry_time = now + step;
        }
        return;
    }

    if (g_dhcp_state == DHCP_STATE_RENEWING) {
        if (g_dhcp_t2_time > 0 && now >= g_dhcp_t2_time) {
            // Enter REBINDING: broadcast DHCPREQUEST to any server.
            g_dhcp_state = DHCP_STATE_REBINDING;
            g_dhcp_retries = 0;
            dhcp_send_packet(DHCPREQUEST, g_ip, 0, 0xFFFFFFFFU, 0);
            uint64_t rem = g_dhcp_expire_time > now ? (g_dhcp_expire_time - now) : 0;
            uint64_t step = rem / 2U;
            if (step < 5000U) step = 5000U;
            if (step > 60000U) step = 60000U;
            g_dhcp_retry_time = now + step;
        } else if (g_dhcp_retry_time > 0 && now >= g_dhcp_retry_time) {
            uint32_t dst = is_valid_unicast_ip(g_dhcp_server_ip)
                ? g_dhcp_server_ip : 0xFFFFFFFFU;
            dhcp_send_packet(DHCPREQUEST, g_ip, 0, dst, 0);
            uint64_t rem = g_dhcp_t2_time > now ? (g_dhcp_t2_time - now) : 0;
            uint64_t step = rem / 2U;
            if (step < 5000U) step = 5000U;
            if (step > 60000U) step = 60000U;
            g_dhcp_retry_time = now + step;
        }
        return;
    }

    if (g_dhcp_state == DHCP_STATE_REBINDING) {
        if (g_dhcp_expire_time > 0 && now >= g_dhcp_expire_time) {
            neva_log_warn("tcpipd: DHCP lease expired, restarting discover");
            g_ip = 0;
            g_dhcp_t1_time = 0;
            g_dhcp_t2_time = 0;
            g_dhcp_expire_time = 0;
            tcpip_dhcp_start();
        } else if (g_dhcp_retry_time > 0 && now >= g_dhcp_retry_time) {
            dhcp_send_packet(DHCPREQUEST, g_ip, 0, 0xFFFFFFFFU, 0);
            uint64_t rem = g_dhcp_expire_time > now ? (g_dhcp_expire_time - now) : 0;
            uint64_t step = rem / 2U;
            if (step < 5000U) step = 5000U;
            if (step > 60000U) step = 60000U;
            g_dhcp_retry_time = now + step;
        }
    }
}

void tcpip_dhcp_start(void) {
    // Generate unpredictable 32-bit DHCP XID (SN-NET-03 / SN-NET-06).
    g_dhcp_xid = tcpip_random_u32();
    if (g_dhcp_xid == 0) g_dhcp_xid = 0x53494C54U;
    g_dhcp_server_ip = 0;
    g_dhcp_offered_ip = 0;
    g_dhcp_t1_time = 0;
    g_dhcp_t2_time = 0;
    g_dhcp_expire_time = 0;
    g_dhcp_state = DHCP_STATE_SELECTING;
    g_dhcp_retries = 0;
    g_dhcp_retry_time = tcpip_uptime_ms() + DHCP_RETRY_MS;
    tcpip_dhcp_build_packet(DHCPDISCOVER, 0);
    neva_log_info("tcpipd: DHCP discover sent");
}
