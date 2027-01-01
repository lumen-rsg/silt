#include "net_packet.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int expect(int condition, const char* message) {
    if (condition) return 0;
    fprintf(stderr, "test_net_packet: %s\n", message);
    return 1;
}

int main(void) {
    int failures = 0;

    // 1. IPv4 / UDP / DHCP tests.
    uint8_t frame[42] = {0};
    frame[12] = 0x08;
    frame[13] = 0x00;
    frame[14] = 0x45;
    frame[17] = 28;
    frame[23] = NET_IP_PROTO_UDP;
    frame[35] = 67;
    frame[37] = 68;
    frame[39] = 8;
    NetPacketView packet;
    failures += expect(net_packet_parse(frame, sizeof(frame), &packet) == 0
                       && packet.source_port == 67
                       && packet.destination_port == 68,
                       "valid IPv4/UDP frame rejected");
    failures += expect(net_packet_parse(frame, 14, &packet) < 0,
                       "truncated IPv4 frame accepted");
    frame[39] = 64;
    failures += expect(net_packet_parse(frame, sizeof(frame), &packet) < 0,
                       "out-of-bounds UDP length accepted");

    uint8_t dhcp[244] = {0};
    dhcp[236] = 0x63;
    dhcp[237] = 0x82;
    dhcp[238] = 0x53;
    dhcp[239] = 0x63;
    dhcp[240] = 53;
    dhcp[241] = 1;
    dhcp[242] = 2;
    dhcp[243] = 255;
    uint8_t message_type = 0;
    failures += expect(net_dhcp_message_type(
        dhcp, sizeof(dhcp), &message_type) == 0 && message_type == 2,
        "valid DHCP options rejected");
    dhcp[241] = 8;
    failures += expect(net_dhcp_message_type(
        dhcp, sizeof(dhcp), &message_type) < 0,
        "truncated DHCP option accepted");

    // 2. IPv6 / ICMPv6 / TCP / UDP frame parsing & loopback ::1 tests (GAP-NET-01).
    uint8_t frame6[14 + 40 + 12] = {0};
    frame6[12] = 0x86;
    frame6[13] = 0xDD;
    frame6[14] = 0x60; // version 6
    frame6[18] = 0x00;
    frame6[19] = 12;   // payload_len = 12 (UDP 8 + 4 bytes)
    frame6[20] = NET_IP_PROTO_UDP;
    frame6[21] = 64;   // hop limit
    frame6[14 + 23] = 1; // src = ::1
    frame6[14 + 39] = 1; // dst = ::1
    frame6[54] = 0x04; frame6[55] = 0xD2; // src_port = 1234
    frame6[56] = 0x16; frame6[57] = 0x2E; // dst_port = 5678
    frame6[58] = 0x00; frame6[59] = 12;   // udp_len = 12
    frame6[62] = 's'; frame6[63] = 'i'; frame6[64] = 'l'; frame6[65] = 't';

    uint16_t udp6_csum = net_ipv6_upper_checksum(
        frame6 + 14 + 8, frame6 + 14 + 24, NET_IP_PROTO_UDP, frame6 + 54, 12);
    frame6[60] = (uint8_t)(udp6_csum >> 8);
    frame6[61] = (uint8_t)(udp6_csum & 0xFFU);

    failures += expect(net_packet_parse(frame6, sizeof(frame6), &packet) == 0
                       && packet.ethertype == NET_ETH_TYPE_IPV6
                       && packet.ip_protocol == NET_IP_PROTO_UDP
                       && packet.source_port == 1234
                       && packet.destination_port == 5678
                       && packet.payload_size == 4,
                       "valid IPv6/UDP loopback frame rejected");
    failures += expect(net_ipv6_upper_checksum(
        frame6 + 14 + 8, frame6 + 14 + 24, NET_IP_PROTO_UDP, frame6 + 54, 12) == 0,
        "IPv6 UDP checksum verification failed");
    failures += expect(net_ipv6_is_loopback(frame6 + 14 + 8)
                       && net_ipv6_is_loopback(frame6 + 14 + 24),
                       "IPv6 ::1 loopback detection failed");

    // Truncated IPv6 header and oversized payload_len must be rejected.
    failures += expect(net_packet_parse(frame6, 14 + 39, &packet) < 0,
                       "truncated IPv6 header accepted");
    frame6[19] = 100;
    failures += expect(net_packet_parse(frame6, sizeof(frame6), &packet) < 0,
                       "oversized IPv6 payload_len accepted");

    // 3. IPv6 EUI-64 link-local, solicited-node multicast, multicast MAC, IPv4-mapped helpers.
    const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    uint8_t ll[16], snm[16], mmac[6], v4m[16];
    net_ipv6_make_link_local(mac, ll);
    const uint8_t expected_ll[16] = {
        0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0x50, 0x54, 0x00, 0xFF, 0xFE, 0x12, 0x34, 0x56
    };
    failures += expect(memcmp(ll, expected_ll, 16) == 0
                       && net_ipv6_is_link_local(ll),
                       "EUI-64 link-local derivation mismatch");

    net_ipv6_make_solicited_node_mcast(ll, snm);
    net_ipv6_multicast_mac(snm, mmac);
    failures += expect(net_ipv6_is_multicast(snm)
                       && snm[11] == 0x01 && snm[12] == 0xFF
                       && snm[13] == 0x12 && snm[14] == 0x34 && snm[15] == 0x56
                       && mmac[0] == 0x33 && mmac[1] == 0x33
                       && mmac[2] == 0xFF && mmac[3] == 0x12
                       && mmac[4] == 0x34 && mmac[5] == 0x56,
                       "solicited-node multicast or MAC mismatch");

    net_ipv6_from_v4mapped(0x0A00020FU, v4m);
    uint32_t decoded_v4 = 0;
    failures += expect(net_ipv6_is_v4mapped(v4m, &decoded_v4)
                       && decoded_v4 == 0x0A00020FU,
                       "IPv4-mapped IPv6 round-trip failed");

    // 4. ICMPv6 Echo + NDP option parsing (valid + zero-length DoS guard + RA prefix).
    uint8_t icmp6_frame[14 + 40 + 8] = {0};
    icmp6_frame[12] = 0x86; icmp6_frame[13] = 0xDD;
    icmp6_frame[14] = 0x60; icmp6_frame[19] = 8;
    icmp6_frame[20] = NET_IP_PROTO_ICMPV6; icmp6_frame[21] = 255;
    memcpy(icmp6_frame + 14 + 8, ll, 16);
    memcpy(icmp6_frame + 14 + 24, snm, 16);
    icmp6_frame[54] = 128; // Echo Request
    uint16_t icmp6_csum = net_ipv6_upper_checksum(
        ll, snm, NET_IP_PROTO_ICMPV6, icmp6_frame + 54, 8);
    icmp6_frame[56] = (uint8_t)(icmp6_csum >> 8);
    icmp6_frame[57] = (uint8_t)(icmp6_csum & 0xFFU);
    failures += expect(net_packet_parse(icmp6_frame, sizeof(icmp6_frame), &packet) == 0
                       && packet.ip_protocol == NET_IP_PROTO_ICMPV6
                       && net_ipv6_upper_checksum(ll, snm, NET_IP_PROTO_ICMPV6,
                                                  packet.transport, packet.transport_size) == 0,
                       "valid ICMPv6 frame rejected");

    uint8_t ndp_opts[8] = { NET_NDP_OPT_SRC_LLADDR, 1, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    uint8_t parsed_mac[6] = {0};
    failures += expect(net_ndp_find_lladdr_option(ndp_opts, sizeof(ndp_opts),
                                                  NET_NDP_OPT_SRC_LLADDR, parsed_mac) == 0
                       && memcmp(parsed_mac, ndp_opts + 2, 6) == 0,
                       "valid NDP SLLAO rejected");
    ndp_opts[1] = 0; // malformed zero-length option
    failures += expect(net_ndp_find_lladdr_option(ndp_opts, sizeof(ndp_opts),
                                                  NET_NDP_OPT_SRC_LLADDR, parsed_mac) < 0,
                       "zero-length NDP option accepted");

    uint8_t ra_opts[32] = {0};
    ra_opts[0] = NET_NDP_OPT_PREFIX_INFO;
    ra_opts[1] = 4;    // 32 bytes
    ra_opts[2] = 64;   // /64
    ra_opts[3] = 0xC0; // L | A flags
    ra_opts[6] = 0x0E; ra_opts[7] = 0x10; // 3600s valid lifetime
    ra_opts[16] = 0x20; ra_opts[17] = 0x01; ra_opts[18] = 0x0D; ra_opts[19] = 0xB8;
    uint8_t prefix[16] = {0};
    uint8_t plen = 0;
    uint32_t vlt = 0;
    failures += expect(net_ndp_parse_ra_prefix(ra_opts, sizeof(ra_opts),
                                               prefix, &plen, &vlt) == 0
                       && plen == 64 && vlt == 3600U
                       && prefix[0] == 0x20 && prefix[1] == 0x01
                       && prefix[2] == 0x0D && prefix[3] == 0xB8,
                       "valid RA prefix option rejected");

    // 5. 64-bit unrolled branchless checksum verification (odd/even/unaligned/large, SILT-H29).
    uint8_t big_buf[1463];
    for (size_t i = 0; i < sizeof(big_buf); i++) {
        big_buf[i] = (uint8_t)((i * 73U + 19U) & 0xFFU);
    }
    const size_t test_lens[] = { 1, 2, 3, 7, 8, 15, 16, 31, 32, 33, 63, 64, 65, 1459, 1460 };
    for (size_t ti = 0; ti < sizeof(test_lens) / sizeof(test_lens[0]); ti++) {
        size_t tlen = test_lens[ti];
        for (size_t align = 0; align < 3; align++) {
            const uint8_t* p = big_buf + align;
            // Reference 16-bit big-endian RFC 1071 checksum.
            uint32_t ref = 0;
            size_t j = 0;
            for (; j + 1U < tlen; j += 2U) {
                ref += ((uint32_t)p[j] << 8) | (uint32_t)p[j + 1U];
            }
            if (j < tlen) ref += (uint32_t)p[j] << 8;
            while (ref >> 16) ref = (ref & 0xFFFFU) + (ref >> 16);
            uint16_t expected_csum = (uint16_t)~ref;
            uint16_t got_csum = net_csum_fold(net_csum_accum_raw(p, tlen));
            failures += expect(got_csum == expected_csum,
                               "64-bit checksum mismatch against RFC 1071 reference");

            // Reference IPv6 upper-layer checksum.
            uint32_t ref6 = 0;
            uint8_t ptail[8] = {
                (uint8_t)((tlen >> 24) & 0xFFU),
                (uint8_t)((tlen >> 16) & 0xFFU),
                (uint8_t)((tlen >> 8) & 0xFFU),
                (uint8_t)(tlen & 0xFFU),
                0, 0, 0, NET_IP_PROTO_TCP,
            };
            for (size_t k = 0; k < 16; k += 2) {
                ref6 += ((uint32_t)ll[k] << 8) | ll[k + 1];
                ref6 += ((uint32_t)snm[k] << 8) | snm[k + 1];
            }
            for (size_t k = 0; k < 8; k += 2) {
                ref6 += ((uint32_t)ptail[k] << 8) | ptail[k + 1];
            }
            ref6 += ref;
            while (ref6 >> 16) ref6 = (ref6 & 0xFFFFU) + (ref6 >> 16);
            uint16_t expected_v6 = (uint16_t)~ref6;
            uint16_t got_v6 = net_ipv6_upper_checksum(ll, snm, NET_IP_PROTO_TCP, p, tlen);
            failures += expect(got_v6 == expected_v6,
                               "64-bit IPv6 upper checksum mismatch against reference");
        }
    }

    // Carry-wrap edge case (all 0xFF bytes + odd tail).
    uint8_t ones[67];
    memset(ones, 0xFF, sizeof(ones));
    ones[66] = 0x01;
    failures += expect(net_csum_fold(net_csum_accum_raw(ones, sizeof(ones))) == 0xFEFFU,
                       "checksum carry-wrap odd-tail mismatch");

    // 64-bit IPv6 address predicate negative/positive checks.
    uint8_t zero16[16] = {0};
    failures += expect(net_ipv6_is_unspec(zero16) && !net_ipv6_is_loopback(zero16),
                       "IPv6 unspec check failed");
    zero16[15] = 1;
    failures += expect(!net_ipv6_is_unspec(zero16) && net_ipv6_is_loopback(zero16),
                       "IPv6 loopback check failed");
    zero16[7] = 1;
    failures += expect(!net_ipv6_is_loopback(zero16),
                       "IPv6 non-loopback falsely accepted");

    // 6. TCP options parser including RFC 2018 SACK block parsing (kind 5).
    const uint8_t tcp_opts_valid[] = {
        2, 4, 0x05, 0xB4,                               // MSS = 1460
        1, 3, 3, 7,                                     // NOP + WScale = 7
        1, 1, 4, 2,                                     // NOP + NOP + SACK-Permitted
        1, 1, 5, 18,                                    // NOP + NOP + SACK (2 blocks)
        0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x15, 0xB4, // [0x1000, 0x15B4)
        0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x2B, 0x68, // [0x2000, 0x2B68)
    };
    NetTcpOptions topts;
    net_tcp_parse_options(tcp_opts_valid, sizeof(tcp_opts_valid), &topts);
    failures += expect(topts.has_mss && topts.mss == 1460U
                       && topts.has_wscale && topts.wscale == 7U
                       && topts.sack_permitted == 1U
                       && topts.sack_count == 2U
                       && topts.sack_blocks[0].left == 0x1000U
                       && topts.sack_blocks[0].right == 0x15B4U
                       && topts.sack_blocks[1].left == 0x2000U
                       && topts.sack_blocks[1].right == 0x2B68U,
                       "valid TCP MSS/WScale/SACK options parsing failed");

    // Malformed SACK options (bad length, truncated, inverted range) must fail safely.
    const uint8_t tcp_opts_bad_len[] = { 5, 6, 0, 0, 0, 1 };
    net_tcp_parse_options(tcp_opts_bad_len, sizeof(tcp_opts_bad_len), &topts);
    failures += expect(topts.sack_count == 0U,
                       "malformed SACK length should produce 0 blocks");

    const uint8_t tcp_opts_inverted[] = {
        5, 10,
        0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x10, 0x00, // left > right
    };
    net_tcp_parse_options(tcp_opts_inverted, sizeof(tcp_opts_inverted), &topts);
    failures += expect(topts.sack_count == 0U,
                       "inverted SACK block should be ignored");

    const uint8_t tcp_opts_trunc[] = { 5, 18, 0, 0, 0, 1, 0, 0, 0, 2 };
    net_tcp_parse_options(tcp_opts_trunc, sizeof(tcp_opts_trunc), &topts);
    failures += expect(topts.sack_count == 0U,
                       "truncated SACK option should be ignored");

    if (failures != 0) return 1;
    puts("test_net_packet: PASS");
    return 0;
}
