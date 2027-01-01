//
// Pure packet validation for tcpipd's untrusted virtio-net input.
//

#include "net_packet.h"

#include <stddef.h>
#include <stdint.h>

#define ETH_HEADER_SIZE   14U
#define IPV4_HEADER_MIN   20U
#define IPV6_HEADER_SIZE  40U
#define UDP_HEADER_SIZE   8U
#define TCP_HEADER_MIN    20U
#define ICMP_HEADER_MIN   8U
#define ICMPV6_HEADER_MIN 8U
#define ARP_PACKET_SIZE   28U
#define DHCP_FIXED_SIZE   240U

static uint16_t read_be16(const uint8_t* data) {
    return (uint16_t)((uint16_t)data[0] << 8 | data[1]);
}

static uint32_t read_be32(const uint8_t* data) {
    return ((uint32_t)data[0] << 24)
         | ((uint32_t)data[1] << 16)
         | ((uint32_t)data[2] << 8)
         | (uint32_t)data[3];
}

static int parse_transport(NetPacketView* view) {
    if (view->ip_protocol == NET_IP_PROTO_UDP) {
        if (view->transport_size < UDP_HEADER_SIZE) return -1;
        uint16_t udp_size = read_be16(view->transport + 4);
        if (udp_size < UDP_HEADER_SIZE || udp_size > view->transport_size) return -1;
        view->source_port = read_be16(view->transport);
        view->destination_port = read_be16(view->transport + 2);
        view->payload = view->transport + UDP_HEADER_SIZE;
        view->payload_size = udp_size - UDP_HEADER_SIZE;
    } else if (view->ip_protocol == NET_IP_PROTO_TCP) {
        if (view->transport_size < TCP_HEADER_MIN) return -1;
        size_t tcp_header_size = (size_t)(view->transport[12] >> 4) * 4;
        if (tcp_header_size < TCP_HEADER_MIN
            || tcp_header_size > view->transport_size) return -1;
        view->source_port = read_be16(view->transport);
        view->destination_port = read_be16(view->transport + 2);
        view->payload = view->transport + tcp_header_size;
        view->payload_size = view->transport_size - tcp_header_size;
    } else if (view->ip_protocol == NET_IP_PROTO_ICMP
               && view->transport_size < ICMP_HEADER_MIN) {
        return -1;
    } else if (view->ip_protocol == NET_IP_PROTO_ICMPV6
               && view->transport_size < ICMPV6_HEADER_MIN) {
        return -1;
    }
    return 0;
}

int net_packet_parse(const void* frame, size_t size, NetPacketView* view) {
    if (!frame || !view || size < ETH_HEADER_SIZE) return -1;
    const uint8_t* bytes = frame;
    *view = (NetPacketView){0};
    view->ethertype = read_be16(bytes + 12);
    view->ethernet_payload = bytes + ETH_HEADER_SIZE;
    view->ethernet_payload_size = size - ETH_HEADER_SIZE;

    if (view->ethertype == NET_ETH_TYPE_ARP) {
        if (view->ethernet_payload_size < ARP_PACKET_SIZE) return -1;
        view->payload = view->ethernet_payload;
        view->payload_size = ARP_PACKET_SIZE;
        return 0;
    }
    if (view->ethertype == NET_ETH_TYPE_IPV6) {
        const uint8_t* ip6 = view->ethernet_payload;
        size_t available = view->ethernet_payload_size;
        if (available < IPV6_HEADER_SIZE || (ip6[0] >> 4) != 6U) return -1;
        uint16_t payload_len = read_be16(ip6 + 4);
        if ((size_t)IPV6_HEADER_SIZE + (size_t)payload_len > available) return -1;
        view->ip_protocol = ip6[6];
        view->transport = ip6 + IPV6_HEADER_SIZE;
        view->transport_size = payload_len;
        view->payload = view->transport;
        view->payload_size = view->transport_size;
        return parse_transport(view);
    }
    if (view->ethertype != NET_ETH_TYPE_IPV4) return 0;

    const uint8_t* ip = view->ethernet_payload;
    size_t available = view->ethernet_payload_size;
    if (available < IPV4_HEADER_MIN || (ip[0] >> 4) != 4) return -1;
    size_t header_size = (size_t)(ip[0] & 0x0FU) * 4;
    uint16_t total_size = read_be16(ip + 2);
    uint16_t fragment = read_be16(ip + 6);
    if (header_size < IPV4_HEADER_MIN || header_size > total_size
        || total_size > available || (fragment & 0x3FFFU) != 0) {
        return -1;
    }

    view->ip_protocol = ip[9];
    view->transport = ip + header_size;
    view->transport_size = total_size - header_size;
    view->payload = view->transport;
    view->payload_size = view->transport_size;
    return parse_transport(view);
}

int net_dhcp_message_type(const void* packet, size_t size, uint8_t* message_type) {
    if (!packet || !message_type || size < DHCP_FIXED_SIZE) return -1;
    const uint8_t* data = packet;
    if (data[236] != 0x63 || data[237] != 0x82
        || data[238] != 0x53 || data[239] != 0x63) {
        return -1;
    }

    uint8_t found = 0;
    size_t position = DHCP_FIXED_SIZE;
    while (position < size) {
        uint8_t option = data[position++];
        if (option == 255) break;
        if (option == 0) continue;
        if (position >= size) return -1;
        size_t option_size = data[position++];
        if (option_size > size - position) return -1;
        if (option == 53) {
            if (option_size != 1) return -1;
            found = data[position];
        }
        position += option_size;
    }
    if (found == 0) return -1;
    *message_type = found;
    return 0;
}

uint64_t net_csum_accum_raw(const void* data_ptr, size_t len) {
    if (!data_ptr || len == 0) return 0;
    const uint8_t* data = (const uint8_t*)data_ptr;
    uint64_t acc = 0;

    // 4x unrolled branchless 64-bit load -> dual 32-bit accumulation.
    // Max packet length is 65535 B (~16K 32-bit words): sum < 7.1e13 << 2^64.
    while (len >= 32U) {
        uint64_t w0, w1, w2, w3;
        __builtin_memcpy(&w0, data + 0, 8);
        __builtin_memcpy(&w1, data + 8, 8);
        __builtin_memcpy(&w2, data + 16, 8);
        __builtin_memcpy(&w3, data + 24, 8);
        acc += (w0 & 0xFFFFFFFFULL) + (w0 >> 32);
        acc += (w1 & 0xFFFFFFFFULL) + (w1 >> 32);
        acc += (w2 & 0xFFFFFFFFULL) + (w2 >> 32);
        acc += (w3 & 0xFFFFFFFFULL) + (w3 >> 32);
        data += 32;
        len -= 32;
    }
    while (len >= 8U) {
        uint64_t w;
        __builtin_memcpy(&w, data, 8);
        acc += (w & 0xFFFFFFFFULL) + (w >> 32);
        data += 8;
        len -= 8;
    }
    if (len >= 4U) {
        uint32_t w32;
        __builtin_memcpy(&w32, data, 4);
        acc += (uint64_t)w32;
        data += 4;
        len -= 4;
    }
    if (len >= 2U) {
        uint16_t w16;
        __builtin_memcpy(&w16, data, 2);
        acc += (uint64_t)w16;
        data += 2;
        len -= 2;
    }
    if (len == 1U) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
        acc += (uint64_t)data[0];
#else
        acc += (uint64_t)data[0] << 8;
#endif
    }
    return acc;
}

uint16_t net_csum_fold(uint64_t acc) {
    acc = (acc & 0xFFFFFFFFULL) + (acc >> 32);
    uint32_t s = (uint32_t)(acc & 0xFFFFFFFFULL) + (uint32_t)(acc >> 32);
    s = (s & 0xFFFFU) + (s >> 16);
    s = (s & 0xFFFFU) + (s >> 16);
    uint16_t folded = (uint16_t)s;
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    folded = (uint16_t)((folded << 8) | (folded >> 8));
#endif
    return (uint16_t)~folded;
}

uint16_t net_ipv6_upper_checksum(const uint8_t src[16], const uint8_t dst[16],
                                 uint8_t next_hdr, const void* payload,
                                 size_t payload_len) {
    uint8_t pseudo_tail[8];
    uint32_t len32 = (uint32_t)payload_len;
    pseudo_tail[0] = (uint8_t)((len32 >> 24) & 0xFFU);
    pseudo_tail[1] = (uint8_t)((len32 >> 16) & 0xFFU);
    pseudo_tail[2] = (uint8_t)((len32 >> 8) & 0xFFU);
    pseudo_tail[3] = (uint8_t)(len32 & 0xFFU);
    pseudo_tail[4] = 0;
    pseudo_tail[5] = 0;
    pseudo_tail[6] = 0;
    pseudo_tail[7] = next_hdr;

    // Accumulate 40-byte pseudo-header + payload into one 64-bit accumulator
    // and fold once at the end (SILT-H29).
    uint64_t acc = net_csum_accum_raw(src, 16)
                 + net_csum_accum_raw(dst, 16)
                 + net_csum_accum_raw(pseudo_tail, 8);
    if (payload && payload_len > 0) {
        acc += net_csum_accum_raw(payload, payload_len);
    }
    return net_csum_fold(acc);
}

void net_ipv6_make_link_local(const uint8_t mac[6], uint8_t out[16]) {
    for (int i = 0; i < 16; i++) out[i] = 0;
    out[0] = 0xFEU;
    out[1] = 0x80U;
    out[8] = (uint8_t)(mac[0] ^ 0x02U);
    out[9] = mac[1];
    out[10] = mac[2];
    out[11] = 0xFFU;
    out[12] = 0xFEU;
    out[13] = mac[3];
    out[14] = mac[4];
    out[15] = mac[5];
}

void net_ipv6_make_solicited_node_mcast(const uint8_t target[16], uint8_t out[16]) {
    for (int i = 0; i < 16; i++) out[i] = 0;
    out[0] = 0xFFU;
    out[1] = 0x02U;
    out[11] = 0x01U;
    out[12] = 0xFFU;
    out[13] = target[13];
    out[14] = target[14];
    out[15] = target[15];
}

void net_ipv6_multicast_mac(const uint8_t dst_ip6[16], uint8_t mac_out[6]) {
    mac_out[0] = 0x33U;
    mac_out[1] = 0x33U;
    mac_out[2] = dst_ip6[12];
    mac_out[3] = dst_ip6[13];
    mac_out[4] = dst_ip6[14];
    mac_out[5] = dst_ip6[15];
}

int net_ipv6_is_unspec(const uint8_t addr[16]) {
    uint64_t lo, hi;
    __builtin_memcpy(&lo, addr, 8);
    __builtin_memcpy(&hi, addr + 8, 8);
    return (lo | hi) == 0ULL;
}

int net_ipv6_is_loopback(const uint8_t addr[16]) {
    uint64_t lo, hi;
    __builtin_memcpy(&lo, addr, 8);
    __builtin_memcpy(&hi, addr + 8, 8);
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    return lo == 0ULL && hi == (1ULL << 56);
#else
    return lo == 0ULL && hi == 1ULL;
#endif
}

int net_ipv6_is_multicast(const uint8_t addr[16]) {
    return addr[0] == 0xFFU;
}

int net_ipv6_is_link_local(const uint8_t addr[16]) {
    return addr[0] == 0xFEU && (addr[1] & 0xC0U) == 0x80U;
}

int net_ipv6_is_v4mapped(const uint8_t addr[16], uint32_t* ipv4_out) {
    uint64_t lo;
    uint32_t mid;
    __builtin_memcpy(&lo, addr, 8);
    __builtin_memcpy(&mid, addr + 8, 4);
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    if (lo != 0ULL || mid != 0xFFFF0000U) return 0;
#else
    if (lo != 0ULL || mid != 0x0000FFFFU) return 0;
#endif
    if (ipv4_out) {
        *ipv4_out = read_be32(addr + 12);
    }
    return 1;
}

void net_ipv6_from_v4mapped(uint32_t ipv4, uint8_t out[16]) {
    for (int i = 0; i < 10; i++) out[i] = 0;
    out[10] = 0xFFU;
    out[11] = 0xFFU;
    out[12] = (uint8_t)((ipv4 >> 24) & 0xFFU);
    out[13] = (uint8_t)((ipv4 >> 16) & 0xFFU);
    out[14] = (uint8_t)((ipv4 >> 8) & 0xFFU);
    out[15] = (uint8_t)(ipv4 & 0xFFU);
}

void net_tcp_parse_options(const void* opts, size_t opts_len, NetTcpOptions* out) {
    if (!out) return;
    *out = (NetTcpOptions){0};
    if (!opts || opts_len == 0U) return;
    const uint8_t* opt = (const uint8_t*)opts;
    size_t pos = 0U;
    while (pos < opts_len) {
        uint8_t kind = opt[pos];
        if (kind == 0U) break; // EOL
        if (kind == 1U) {      // NOP
            pos++;
            continue;
        }
        if (pos + 1U >= opts_len) break;
        uint8_t olen = opt[pos + 1U];
        if (olen < 2U || (size_t)olen > opts_len - pos) break;
        if (kind == 2U && olen == 4U) {
            out->has_mss = 1U;
            out->mss = read_be16(opt + pos + 2U);
        } else if (kind == 3U && olen == 3U) {
            out->has_wscale = 1U;
            out->wscale = opt[pos + 2U] > 14U ? 14U : opt[pos + 2U];
        } else if (kind == 4U && olen == 2U) {
            out->sack_permitted = 1U;
        } else if (kind == 5U && olen >= 10U && ((olen - 2U) % 8U) == 0U) {
            // RFC 2018 SACK blocks: 8 bytes per [left_edge, right_edge) pair.
            uint32_t nblocks = (uint32_t)(olen - 2U) / 8U;
            for (uint32_t b = 0U;
                 b < nblocks && out->sack_count < NET_TCP_SACK_MAX_BLOCKS;
                 b++) {
                size_t boff = pos + 2U + (size_t)b * 8U;
                uint32_t left = read_be32(opt + boff);
                uint32_t right = read_be32(opt + boff + 4U);
                if ((int32_t)(right - left) > 0) {
                    out->sack_blocks[out->sack_count].left = left;
                    out->sack_blocks[out->sack_count].right = right;
                    out->sack_count++;
                }
            }
        }
        pos += olen;
    }
}

int net_ndp_find_lladdr_option(const void* opts, size_t opts_len,
                               uint8_t opt_type, uint8_t mac_out[6]) {
    if (!opts || !mac_out) return -1;
    const uint8_t* p = (const uint8_t*)opts;
    size_t pos = 0;
    while (pos + 2U <= opts_len) {
        uint8_t type = p[pos];
        uint8_t len_units = p[pos + 1U];
        if (len_units == 0) return -1; // RFC 4861: zero-length option is malformed
        size_t opt_bytes = (size_t)len_units * 8U;
        if (opt_bytes > opts_len - pos) return -1;
        if (type == opt_type && opt_bytes >= 8U) {
            for (int i = 0; i < 6; i++) mac_out[i] = p[pos + 2U + (size_t)i];
            return 0;
        }
        pos += opt_bytes;
    }
    return -1;
}

int net_ndp_parse_ra_prefix(const void* opts, size_t opts_len,
                            uint8_t prefix_out[16], uint8_t* prefix_len_out,
                            uint32_t* valid_lifetime_out) {
    if (!opts || !prefix_out || !prefix_len_out) return -1;
    const uint8_t* p = (const uint8_t*)opts;
    size_t pos = 0;
    while (pos + 2U <= opts_len) {
        uint8_t type = p[pos];
        uint8_t len_units = p[pos + 1U];
        if (len_units == 0) return -1;
        size_t opt_bytes = (size_t)len_units * 8U;
        if (opt_bytes > opts_len - pos) return -1;
        if (type == NET_NDP_OPT_PREFIX_INFO && opt_bytes == 32U) {
            uint8_t plen = p[pos + 2U];
            uint8_t flags = p[pos + 3U];
            uint32_t valid_lt = read_be32(p + pos + 4U);
            // Require Autonomous flag (0x40), /64 prefix, and non-zero valid lifetime.
            if (plen == 64U && (flags & 0x40U) != 0 && valid_lt > 0) {
                for (int i = 0; i < 16; i++) prefix_out[i] = p[pos + 16U + (size_t)i];
                *prefix_len_out = plen;
                if (valid_lifetime_out) *valid_lifetime_out = valid_lt;
                return 0;
            }
        }
        pos += opt_bytes;
    }
    return -1;
}
