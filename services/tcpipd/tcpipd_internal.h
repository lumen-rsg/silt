#pragma once

#include "libneva.h"
#include "device_service.h"
#include "net_packet.h"

#define INITD_CONTROL_READY 1U
#define TCPIP_INTERNAL_RX_WAKE    0x7FFF0001U
#define TCPIP_INTERNAL_TIMER_WAKE 0x7FFF0002U

#define ETH_ADDR_LEN     6
#define ETH_TYPE_ARP     0x0806
#define ETH_TYPE_IPV4    0x0800

#define IP_PROTO_ICMP    1
#define IP_PROTO_TCP     6
#define IP_PROTO_UDP     17
#define IP_VERSION_IHL   0x45

#define ICMP_TYPE_ECHO_REPLY   0
#define ICMP_TYPE_ECHO_REQUEST 8

#define TCP_FIN   0x01
#define TCP_SYN   0x02
#define TCP_RST   0x04
#define TCP_PSH   0x08
#define TCP_ACK   0x10

#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPACK      5

#define TCP_CLOSED       TCPIP_TCP_CLOSED
#define TCP_LISTEN       TCPIP_TCP_LISTEN
#define TCP_SYN_SENT     TCPIP_TCP_SYN_SENT
#define TCP_SYN_RECEIVED TCPIP_TCP_SYN_RECEIVED
#define TCP_ESTABLISHED  TCPIP_TCP_ESTABLISHED
#define TCP_FIN_WAIT_1   TCPIP_TCP_FIN_WAIT_1
#define TCP_FIN_WAIT_2   TCPIP_TCP_FIN_WAIT_2
#define TCP_CLOSING      TCPIP_TCP_CLOSING
#define TCP_TIME_WAIT    TCPIP_TCP_TIME_WAIT
#define TCP_CLOSE_WAIT   TCPIP_TCP_CLOSE_WAIT
#define TCP_LAST_ACK     TCPIP_TCP_LAST_ACK

#define MAX_SOCKETS       128
#define SOCK_BUF_CAP      65536U
#define MAX_UDP_PACKETS   128
#define UDP_PAYLOAD_MAX   1500U
#define MAX_PENDING_CONNS 16
#define MAX_TCP_OOO_SEGS  32
#define TCP_OOO_DATA_MAX  1460U
#define ARP_CACHE_SIZE    32
#define ARP_PENDING_PKTS  4
#define LO_QUEUE_CAP      16
#define TCP_WINDOW        16384U
#define TCP_MSS           1400U
#define TCP_RETRANSMIT_MS 500U
#define TCP_MAX_RETRIES   5
#define FRAME_BUF_SIZE    1514U
#define DHCP_RETRY_MS     500U
#define DHCP_MAX_RETRIES  6

typedef struct {
    uint8_t  dst[ETH_ADDR_LEN];
    uint8_t  src[ETH_ADDR_LEN];
    uint16_t type;
} EthHeader;

typedef struct {
    uint8_t  version_ihl;
    uint8_t  dscp_ecn;
    uint16_t total_len;
    uint16_t id;
    uint16_t flags_offset;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} Ipv4Header;

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} UdpHeader;

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint8_t  data_offset;
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
} TcpHeader;

typedef struct __attribute__((packed)) {
    uint16_t hardware_type;
    uint16_t protocol_type;
    uint8_t  hardware_len;
    uint8_t  protocol_len;
    uint16_t operation;
    uint8_t  sender_mac[ETH_ADDR_LEN];
    uint32_t sender_ip;
    uint8_t  target_mac[ETH_ADDR_LEN];
    uint32_t target_ip;
} ArpPacket;

_Static_assert(sizeof(ArpPacket) == 28, "ArpPacket must be 28 bytes");

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} IcmpHeader;

typedef struct {
    uint8_t  used;
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t len;
    int      next;
    uint8_t  data[UDP_PAYLOAD_MAX];
} UdpPacketSlot;

typedef struct {
    uint8_t  used;
    int      next;
    uint32_t seq;
    uint16_t len;
    uint8_t  data[TCP_OOO_DATA_MAX];
} TcpOooSlot;

typedef struct {
    uint8_t  active;
    uint8_t  type;
    uint8_t  shut_rd;
    uint8_t  shut_wr;
    uint8_t  reuseaddr;
    uint8_t  nodelay;
    uint16_t refcount;
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    int32_t  last_error;

    int      udp_head;
    int      udp_tail;
    int      udp_count;

    int      tcp_state;
    uint32_t seq_num;
    uint32_t send_una_seq;
    uint32_t ack_num;
    uint32_t send_buf_len;
    uint32_t recv_buf_len;
    int      ooo_head;
    uint64_t retransmit_time;
    int      retransmit_count;
    uint8_t  ack_pending;
    uint8_t  ack_packets;

    int      pending[MAX_PENDING_CONNS];
    int      pending_count;
} Socket;

typedef struct {
    uint32_t ip;
    uint8_t  mac[ETH_ADDR_LEN];
    uint64_t timestamp;
    uint8_t  valid;
} ArpEntry;

typedef struct {
    uint8_t  used;
    uint32_t route_ip;
    uint32_t len;
    uint8_t  pkt[FRAME_BUF_SIZE - sizeof(EthHeader)];
} ArpPendingPkt;

typedef struct {
    uint32_t src_ip;
    uint32_t dst_ip;
    uint8_t  protocol;
    uint16_t len;
    uint8_t  data[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)];
} LoopbackPkt;

extern uint8_t  g_mac[ETH_ADDR_LEN];
extern uint32_t g_ip;
extern uint32_t g_gateway_ip;
extern uint32_t g_subnet_mask;
extern uint32_t g_dns_ip;
extern uint32_t g_next_port;
extern int      g_net_ready;

extern Socket        g_sockets[MAX_SOCKETS];
extern uint8_t       g_sock_send_bufs[MAX_SOCKETS][SOCK_BUF_CAP];
extern uint8_t       g_sock_recv_bufs[MAX_SOCKETS][SOCK_BUF_CAP];
extern UdpPacketSlot g_udp_pool[MAX_UDP_PACKETS];
extern TcpOooSlot    g_tcp_ooo_pool[MAX_TCP_OOO_SEGS];

extern ArpEntry      g_arp_cache[ARP_CACHE_SIZE];
extern ArpPendingPkt g_arp_pending[ARP_PENDING_PKTS];
extern uint32_t      g_arp_pending_ip;
extern uint64_t      g_arp_pending_time;
extern int           g_arp_pending_count;

extern LoopbackPkt   g_lo_queue[LO_QUEUE_CAP];
extern uint32_t      g_lo_head;
extern uint32_t      g_lo_count;

extern int      g_dhcp_state;
extern uint32_t g_dhcp_xid;
extern int      g_dhcp_retries;
extern uint64_t g_dhcp_retry_time;
extern uint32_t g_dhcp_server_ip;

extern uint32_t g_system_h;
extern uint32_t g_net_h;
extern uint32_t g_net_ring_h;
extern uint32_t g_net_event_h;
extern NevaPacketRingHeaderV1* g_net_ring;
extern uint32_t g_net_packet_id;
extern uint32_t g_my_pid;
extern uint32_t g_state_event;
extern uint16_t g_ip_id;

static inline uint16_t htons(uint16_t v) {
    return (uint16_t)(((v & 0xFFU) << 8) | ((v >> 8) & 0xFFU));
}

static inline uint32_t htonl(uint32_t v) {
    return ((v & 0xFFU) << 24) | (((v >> 8) & 0xFFU) << 16)
         | (((v >> 16) & 0xFFU) << 8) | ((v >> 24) & 0xFFU);
}

static inline uint16_t ntohs(uint16_t v) { return htons(v); }
static inline uint32_t ntohl(uint32_t v) { return htonl(v); }

static inline uint32_t pack_ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16)
         | ((uint32_t)c << 8) | (uint32_t)d;
}

static inline int is_loopback_ip(uint32_t ip) {
    return (ip >> 24) == 127U;
}

// net_ring.c
uint64_t tcpip_uptime_ms(void);
void tcpip_notify_state(void);
uint16_t tcpip_compute_checksum(const uint8_t* data, uint32_t len);
void tcpip_checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len);
int tcpip_net_send(const uint8_t* frame, uint32_t len);
int tcpip_net_recv(uint8_t* buf, uint32_t size);
int tcpip_net_open_ring(void);

// link_arp.c
int tcpip_eth_send(const uint8_t* dst_mac, uint16_t ethertype,
                   const uint8_t* payload, uint32_t len);
void tcpip_arp_send_request(uint32_t target_ip);
void tcpip_arp_cache_update(uint32_t ip, const uint8_t* mac);
const uint8_t* tcpip_arp_resolve(uint32_t ip);
void tcpip_arp_process(const uint8_t* data, uint32_t len);

// ipv4.c
int tcpip_ipv4_send(uint32_t dst_ip, uint8_t protocol,
                    const uint8_t* payload, uint32_t len);
void tcpip_ipv4_deliver_payload(uint32_t src_ip, uint32_t dst_ip,
                                uint8_t protocol, const uint8_t* payload,
                                uint32_t len);
void tcpip_ipv4_process(const uint8_t* data, uint32_t len);
int tcpip_drain_loopback(void);

// udp_dhcp.c
void tcpip_udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                           uint16_t dst_port, const uint8_t* data,
                           uint32_t len);
void tcpip_udp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len);
void tcpip_dhcp_build_packet(uint8_t msg_type, uint32_t requested_ip);
void tcpip_dhcp_process(const uint8_t* data, uint32_t len);
void tcpip_dhcp_start(void);

// tcp.c
uint16_t tcpip_alloc_ephemeral_port(void);
int tcpip_socket_index(const Socket* s);
void tcpip_free_udp_queue(Socket* s);
void tcpip_free_ooo_queue(Socket* s);
uint16_t tcpip_socket_window(const Socket* s);
void tcpip_tcp_send_segment_win(uint32_t src_ip, uint32_t dst_ip,
                                uint16_t src_port, uint16_t dst_port,
                                uint32_t seq, uint32_t ack, uint8_t flags,
                                const uint8_t* data, uint16_t data_len,
                                uint16_t window);
void tcpip_tcp_send_segment(uint32_t src_ip, uint32_t dst_ip,
                            uint16_t src_port, uint16_t dst_port,
                            uint32_t seq, uint32_t ack, uint8_t flags,
                            const uint8_t* data, uint16_t data_len);
void tcpip_tcp_send_rst(uint32_t src_ip, uint32_t dst_ip,
                        uint16_t src_port, uint16_t dst_port,
                        uint32_t seq);
uint32_t tcpip_socket_ready_mask(const Socket* s);
void tcpip_tcp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len);
void tcpip_tcp_flush_acks(void);

// ipc.c
void tcpip_handle_request(IpcMessage* msg);

// rendezvous.c
int64_t tcpip_rendezvous_register(uint64_t lo, uint64_t hi, uint32_t handle);
int64_t tcpip_rendezvous_lookup(uint64_t lo, uint64_t hi, uint32_t* dup_out);
int64_t tcpip_rendezvous_unregister(uint64_t lo, uint64_t hi);
