//
// Length-checked Ethernet/IPv4/IPv6 transport parser shared with host tests.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#define NET_ETH_TYPE_IPV4   0x0800U
#define NET_ETH_TYPE_ARP    0x0806U
#define NET_ETH_TYPE_IPV6   0x86DDU
#define NET_IP_PROTO_ICMP   1U
#define NET_IP_PROTO_TCP    6U
#define NET_IP_PROTO_UDP    17U
#define NET_IP_PROTO_ICMPV6 58U

#define NET_NDP_OPT_SRC_LLADDR 1U
#define NET_NDP_OPT_TGT_LLADDR 2U
#define NET_NDP_OPT_PREFIX_INFO 3U

typedef struct {
    uint16_t ethertype;
    uint8_t ip_protocol;
    const uint8_t* ethernet_payload;
    size_t ethernet_payload_size;
    const uint8_t* transport;
    size_t transport_size;
    const uint8_t* payload;
    size_t payload_size;
    uint16_t source_port;
    uint16_t destination_port;
} NetPacketView;

// Returns 0 for a structurally valid supported frame and -1 for malformed data.
int net_packet_parse(const void* frame, size_t size, NetPacketView* view);

// Parse a bounded DHCP option stream after the fixed 240-byte BOOTP prefix.
int net_dhcp_message_type(const void* packet, size_t size, uint8_t* message_type);

// Pure IPv6/ICMPv6/NDP and checksum helpers shared with host unit tests.
uint64_t net_csum_accum_raw(const void* data, size_t len);
uint16_t net_csum_fold(uint64_t acc);
uint16_t net_ipv6_upper_checksum(const uint8_t src[16], const uint8_t dst[16],
                                 uint8_t next_hdr, const void* payload,
                                 size_t payload_len);
void net_ipv6_make_link_local(const uint8_t mac[6], uint8_t out[16]);
void net_ipv6_make_solicited_node_mcast(const uint8_t target[16], uint8_t out[16]);
void net_ipv6_multicast_mac(const uint8_t dst_ip6[16], uint8_t mac_out[6]);
int net_ipv6_is_unspec(const uint8_t addr[16]);
int net_ipv6_is_loopback(const uint8_t addr[16]);
int net_ipv6_is_multicast(const uint8_t addr[16]);
int net_ipv6_is_link_local(const uint8_t addr[16]);
int net_ipv6_is_v4mapped(const uint8_t addr[16], uint32_t* ipv4_out);
void net_ipv6_from_v4mapped(uint32_t ipv4, uint8_t out[16]);
#define NET_TCP_SACK_MAX_BLOCKS 4U

typedef struct {
    uint32_t left;
    uint32_t right;
} NetTcpSackBlock;

typedef struct {
    uint8_t         has_mss;
    uint16_t        mss;
    uint8_t         has_wscale;
    uint8_t         wscale;
    uint8_t         sack_permitted;
    uint8_t         sack_count;
    NetTcpSackBlock sack_blocks[NET_TCP_SACK_MAX_BLOCKS];
} NetTcpOptions;

// Parse bounded TCP options (MSS, WScale, SACK-Permitted, RFC 2018 SACK blocks).
void net_tcp_parse_options(const void* opts, size_t opts_len, NetTcpOptions* out);

int net_ndp_find_lladdr_option(const void* opts, size_t opts_len,
                               uint8_t opt_type, uint8_t mac_out[6]);
int net_ndp_parse_ra_prefix(const void* opts, size_t opts_len,
                            uint8_t prefix_out[16], uint8_t* prefix_len_out,
                            uint32_t* valid_lifetime_out);
