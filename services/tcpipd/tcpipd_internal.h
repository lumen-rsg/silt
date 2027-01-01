#pragma once

#include "libneva.h"
#include "device_service.h"
#include "net_packet.h"

#define INITD_CONTROL_READY 1U
#define TCPIP_INTERNAL_RX_WAKE      0x7FFF0001U
#define TCPIP_INTERNAL_TIMER_WAKE   0x7FFF0002U
#define TCPIP_INTERNAL_GRANT_PORT22 0x7FFF0003U
#define TCPIP_OBJECT_ID_SSHD        22ULL

#define ETH_ADDR_LEN     6
#define ETH_TYPE_ARP     0x0806
#define ETH_TYPE_IPV4    0x0800
#define ETH_TYPE_IPV6    0x86DD

#define IP_PROTO_ICMP    1
#define IP_PROTO_TCP     6
#define IP_PROTO_UDP     17
#define IP_PROTO_ICMPV6  58
#define IP_VERSION_IHL   0x45

#define ICMP_TYPE_ECHO_REPLY     0
#define ICMP_TYPE_ECHO_REQUEST   8
#define ICMPV6_TYPE_ECHO_REQUEST 128
#define ICMPV6_TYPE_ECHO_REPLY   129
#define ICMPV6_TYPE_RS           133
#define ICMPV6_TYPE_RA           134
#define ICMPV6_TYPE_NS           135
#define ICMPV6_TYPE_NA           136

#define TCPIP_AF_INET   2U
#define TCPIP_AF_INET6  10U

// Wave 3 IPv6 IPC opcodes (backwards-compatible extension after TCPIP_GETTYPE = 25).
#define TCPIP_SOCKET6      26
#define TCPIP_BIND6        27
#define TCPIP_CONNECT6     28
#define TCPIP_ACCEPT6      29
#define TCPIP_SENDTO6      30
#define TCPIP_RECVFROM6    31
#define TCPIP_GETSOCKNAME6 32
#define TCPIP_GETPEERNAME6 33
#define TCPIP_GETADDR6     34
#define TCPIP_GETOPT       35

#define TCPIP_OPT_IPV6_V6ONLY 3U
#define TCPIP_OPT_ERROR       4U

#define TCPIP_GETSTATE_FLAG_CLEAR_ERROR (1U << 0)

typedef struct {
    uint8_t  addr[16];
    uint16_t port;
    uint16_t data_len;
    uint32_t scope_id;
} TcpipAddr6V1;

_Static_assert(sizeof(TcpipAddr6V1) == 24, "TcpipAddr6V1 layout changed");

typedef struct {
    uint8_t  link_local[16];
    uint8_t  global[16];
    uint32_t flags;
} TcpipAddr6InfoV1;

_Static_assert(sizeof(TcpipAddr6InfoV1) == 36, "TcpipAddr6InfoV1 layout changed");

#define TCPIP_ADDR6_FLAG_LINK_LOCAL (1U << 0)
#define TCPIP_ADDR6_FLAG_GLOBAL     (1U << 1)

#define TCP_FIN   0x01
#define TCP_SYN   0x02
#define TCP_RST   0x04
#define TCP_PSH   0x08
#define TCP_ACK   0x10

#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPACK      5
#define DHCPNAK      6

#define DHCP_STATE_INIT       0
#define DHCP_STATE_SELECTING  1
#define DHCP_STATE_REQUESTING 3
#define DHCP_STATE_BOUND      4
#define DHCP_STATE_RENEWING   5
#define DHCP_STATE_REBINDING  6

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

#define MAX_SOCKETS            512
#define SOCK_MASK_WORDS        ((MAX_SOCKETS + 63) / 64)
#define SOCKET_ID_IDX_BITS     9U
#define SOCKET_ID_IDX_MASK     ((1U << SOCKET_ID_IDX_BITS) - 1U)
#define SOCKET_ID_GEN_BITS     7U
#define SOCKET_ID_GEN_MASK     ((1U << SOCKET_ID_GEN_BITS) - 1U)
#define SOCKET_ID_GEN_MAX      SOCKET_ID_GEN_MASK
#define SOCK_BUF_CAP           65536U
#define SOCK_BUF_MASK          (SOCK_BUF_CAP - 1U)
#define SOCKET_MAX_OWNERS      8
#define TCP_HASH_BUCKETS       256U
#define MAX_UDP_PACKETS        128
#define MAX_UDP_PER_SOCKET     16
#define UDP_PAYLOAD_MAX        1500U
#define MAX_PENDING_CONNS      16
#define MAX_TCP_OOO_SEGS       64
#define MAX_TCP_OOO_PER_SOCKET 24
#define TCP_OOO_DATA_MAX       1460U
#define TCP_SCOREBOARD_MAX     8U
#define ARP_CACHE_SIZE         32
#define ARP_CACHE_TTL_MS       120000U
#define ARP_PENDING_PKTS       4
#define NDP_CACHE_SIZE         32
#define NDP_CACHE_TTL_MS       120000U
#define NDP_PENDING_PKTS       4
#define LO_QUEUE_CAP           64U
#define LO_QUEUE_MASK          (LO_QUEUE_CAP - 1U)
#define LO_QUEUE_DATA_CAP      56U
#define TCP_WINDOW             65535U
#define TCP_MSS                1460U
#define TCP_MSS_V6             1440U
#define TCP_DELAYED_ACK_MS     20U
#define TCP_RTO_INIT_MS        500U
#define TCP_RTO_MIN_MS         200U
#define TCP_RTO_MAX_MS         30000U
#define TCP_PERSIST_INIT_MS    500U
#define TCP_PERSIST_MAX_MS     60000U
#define TCP_RETRANSMIT_MS      TCP_RTO_INIT_MS
#define TCP_SYN_RCVD_TIMEOUT_MS 20000U
#define TCP_MAX_RETRIES        6
#define FRAME_BUF_SIZE         1514U
#define UDP_MAX_IPV4_PAYLOAD   (FRAME_BUF_SIZE - 14U - 20U - 8U)
#define UDP_MAX_IPV6_PAYLOAD   (FRAME_BUF_SIZE - 14U - 40U - 8U)
#define DHCP_RETRY_MS          500U
#define DHCP_RETRY_MAX_MS      60000U
#define DHCP_REQUEST_MAX_RETRIES 4
#define DHCP_MAX_RETRIES       6
#define TCPIP_IPC_MAX_BUF      4088U
#define TCPIP_IPC_CLIENT_CHUNK 4000U
#define TCPIP_PROC_CACHE_TTL_MS 50U

_Static_assert((MAX_SOCKETS % 64) == 0
               && MAX_SOCKETS <= (int)(SOCKET_ID_IDX_MASK + 1U)
               && (SOCKET_ID_IDX_BITS + SOCKET_ID_GEN_BITS) <= 16U,
               "MAX_SOCKETS and socket ID encoding mismatch");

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
    uint32_t ver_tc_fl;
    uint16_t payload_len;
    uint8_t  next_hdr;
    uint8_t  hop_limit;
    uint8_t  src[16];
    uint8_t  dst[16];
} Ipv6Header;

_Static_assert(sizeof(Ipv6Header) == 40, "Ipv6Header must be 40 bytes");

typedef struct {
    uint8_t  used;
    uint8_t  is_v6;
    uint32_t src_ip;
    uint8_t  src_ip6[16];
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
    uint8_t  family;
    uint8_t  v6only;
    uint8_t  peer_is_v6;
    uint8_t  shut_rd;
    uint8_t  shut_wr;
    uint8_t  reuseaddr;
    uint8_t  nodelay;
    uint8_t  generation;
    uint8_t  inheritable;
    uint16_t refcount;
    uint32_t owner_tid;
    uint32_t owner_tgid;
    uint32_t owner_uid;
    uint32_t owners[SOCKET_MAX_OWNERS];
    uint8_t  owner_count;
    uint8_t  in_hash;
    uint8_t  fin_pending;
    uint8_t  rtt_valid;
    uint8_t  rtt_measuring;
    uint8_t  dup_ack_count;
    uint8_t  ooo_count;
    uint8_t  ack_pending;
    uint8_t  ack_packets;
    uint8_t  tx_stalled;
    uint8_t  wscale_enabled;
    uint8_t  snd_wscale;
    uint8_t  rcv_wscale;
    uint8_t  sack_enabled;
    uint8_t  in_recovery;
    uint8_t  has_small_in_flight;
    uint8_t  last_ipc_full_chunk;
    uint8_t  persist_active;
    uint8_t  persist_probe_sent;
    uint8_t  sack_scoreboard_count;
    uint16_t peer_mss;

    uint32_t last_auth_tid;
    uint64_t last_auth_ms;

    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    uint8_t  local_ip6[16];
    uint8_t  remote_ip6[16];
    int32_t  last_error;

    int      hash_next;
    int      parent_idx;
    uint32_t state_event;

    int      udp_head;
    int      udp_tail;
    int      udp_count;

    int      tcp_state;
    uint32_t seq_num;
    uint32_t send_una_seq;
    uint32_t snd_nxt_off;
    uint32_t ack_num;
    uint32_t snd_wnd;
    uint32_t cwnd;
    uint32_t ssthresh;
    uint32_t recover_seq;
    uint32_t bytes_acked;
    uint32_t snd_small_seq;
    uint32_t srtt_ms8;
    uint32_t rttvar_ms4;
    uint32_t rto_ms;
    uint32_t rtt_seq;
    uint64_t rtt_time;

    uint8_t* send_buf;
    uint32_t send_buf_head;
    uint32_t send_buf_len;
    uint8_t* recv_buf;
    uint32_t recv_buf_head;
    uint32_t recv_buf_len;

    int      ooo_head;
    uint64_t retransmit_time;
    uint64_t persist_time;
    uint32_t persist_backoff_ms;
    uint32_t persist_probes;
    uint64_t syn_rcvd_deadline;
    uint64_t ack_deadline;
    uint64_t linger_deadline;
    int      retransmit_count;

    uint32_t        sack_rexmit_seq;
    NetTcpSackBlock sack_scoreboard[TCP_SCOREBOARD_MAX];

    int      pending[MAX_PENDING_CONNS];
    int      pending_count;
} Socket;

#define TCPIP_TX_KIND_RING     0U
#define TCPIP_TX_KIND_LOOPBACK 1U
#define TCPIP_TX_KIND_PENDING  2U

typedef struct {
    uint8_t* payload;
    uint32_t ring_slot;
    uint32_t frame_total;
    uint32_t raw_total;
    uint16_t aux_slot;
    uint8_t  kind;
    uint8_t  is_loopback;
} TcpipTxBuf;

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

typedef struct {
    uint32_t tid;
    uint32_t tgid;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint64_t start_time_ns;
} TcpipCallerInfo;

extern uint8_t  g_mac[ETH_ADDR_LEN];
extern uint32_t g_ip;
extern uint32_t g_gateway_ip;
extern uint32_t g_subnet_mask;
extern uint32_t g_dns_ip;
extern uint32_t g_next_port;
extern int      g_net_ready;

extern Socket        g_sockets[MAX_SOCKETS];
extern uint8_t       g_slot_gen[MAX_SOCKETS];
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
extern uint32_t g_dhcp_offered_ip;
extern uint64_t g_dhcp_t1_time;
extern uint64_t g_dhcp_t2_time;
extern uint64_t g_dhcp_expire_time;

// IPv6 state (ipv6.c)
extern uint8_t  g_ip6_ll[16];
extern int      g_ip6_ll_valid;
extern uint8_t  g_ip6_global[16];
extern int      g_ip6_global_valid;
extern uint8_t  g_ip6_gateway[16];
extern int      g_ip6_gateway_valid;
extern uint64_t g_ndp_pending_time;
extern int      g_ndp_pending_active;
extern uint64_t g_ip6_global_expire_ms;

extern uint32_t g_system_h;
extern uint32_t g_net_h;
extern uint32_t g_net_ring_h;
extern uint32_t g_net_event_h;
extern NevaPacketRingHeaderV1* g_net_ring;
extern uint32_t g_net_packet_id;
extern uint32_t g_my_pid;
extern uint32_t g_state_event;
extern uint16_t g_ip_id;
extern uint64_t g_net_secret[2];
extern uint64_t g_now_ms;

extern uint64_t g_active_sock_mask[SOCK_MASK_WORDS];
extern uint64_t g_ack_pending_mask[SOCK_MASK_WORDS];
extern uint64_t g_tx_stalled_mask[SOCK_MASK_WORDS];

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

static inline int is_valid_unicast_ip(uint32_t ip) {
    uint32_t first = ip >> 24;
    if (ip == 0U || ip == 0xFFFFFFFFU) return 0;
    if (first == 0U || first == 127U || first >= 224U) return 0;
    return 1;
}

static inline int socket_encode_id(int idx, uint8_t gen) {
    return (((int)(gen & SOCKET_ID_GEN_MASK)) << SOCKET_ID_IDX_BITS)
         | (idx & (int)SOCKET_ID_IDX_MASK);
}

// Circular buffer helpers (SOCK_BUF_CAP is a power of two).
static inline void tcpip_ring_write(uint8_t* buf, uint32_t head, uint32_t len,
                                    const uint8_t* src, uint32_t count) {
    if (count == 0) return;
    uint32_t tail = (head + len) & SOCK_BUF_MASK;
    uint32_t first = SOCK_BUF_CAP - tail;
    if (first > count) first = count;
    memcpy(buf + tail, src, first);
    if (count > first) {
        memcpy(buf, src + first, count - first);
    }
}

static inline void tcpip_ring_read_at(const uint8_t* buf, uint32_t head,
                                      uint32_t off, uint8_t* dst,
                                      uint32_t count) {
    if (count == 0) return;
    uint32_t pos = (head + off) & SOCK_BUF_MASK;
    uint32_t first = SOCK_BUF_CAP - pos;
    if (first > count) first = count;
    memcpy(dst, buf + pos, first);
    if (count > first) {
        memcpy(dst + first, buf, count - first);
    }
}

static inline void tcpip_mask_set(uint64_t mask[SOCK_MASK_WORDS], int idx) {
    if (idx >= 0 && idx < MAX_SOCKETS) {
        mask[(uint32_t)idx >> 6] |= 1ULL << ((uint32_t)idx & 63U);
    }
}

static inline void tcpip_mask_clear(uint64_t mask[SOCK_MASK_WORDS], int idx) {
    if (idx >= 0 && idx < MAX_SOCKETS) {
        mask[(uint32_t)idx >> 6] &= ~(1ULL << ((uint32_t)idx & 63U));
    }
}

static inline int tcpip_mask_any(const uint64_t mask[SOCK_MASK_WORDS]) {
    uint64_t acc = 0ULL;
    for (int i = 0; i < SOCK_MASK_WORDS; i++) acc |= mask[i];
    return acc != 0ULL;
}

static inline void tcpip_mask_clear_all(uint64_t mask[SOCK_MASK_WORDS]) {
    for (int i = 0; i < SOCK_MASK_WORDS; i++) mask[i] = 0ULL;
}

// net_ring.c
uint64_t tcpip_refresh_now_ms(void);
uint64_t tcpip_uptime_ms(void);
void tcpip_init_entropy(void);
uint64_t tcpip_siphash24(const uint8_t key[16], const uint8_t* data, size_t len);
uint32_t tcpip_random_u32(void);
int tcpip_lookup_caller(uint32_t tid, TcpipCallerInfo* out);
int tcpip_lookup_caller_ex(uint32_t tid, TcpipCallerInfo* out, int* from_cache_out);
int tcpip_lookup_caller_fresh(uint32_t tid, TcpipCallerInfo* out);
void tcpip_proc_cache_invalidate(uint32_t tid);
int tcpip_is_descendant_of_owners(uint32_t caller_tid,
                                  const uint32_t* owners,
                                  uint8_t owner_count,
                                  uint32_t* out_tgid);
int tcpip_is_descendant_of_owners_info(const TcpipCallerInfo* caller,
                                       const uint32_t* owners,
                                       uint8_t owner_count,
                                       uint32_t* out_tgid);
void tcpip_notify_begin_batch(void);
void tcpip_notify_flush_batch(void);
void tcpip_notify_state(void);
void tcpip_notify_socket(Socket* s);
void tcpip_notify_socket_now(Socket* s);
void tcpip_reap_pid_event_if_unused(uint32_t tgid);
uint32_t tcpip_dup_pid_event(uint32_t tgid);
uint32_t tcpip_dup_socket_event(Socket* s);
void tcpip_close_socket_event(Socket* s);
uint16_t tcpip_compute_checksum(const uint8_t* data, uint32_t len);
void tcpip_checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len);
uint8_t* tcpip_net_tx_acquire(uint32_t len, uint32_t* slot_out);
int tcpip_net_tx_commit(uint32_t slot, uint32_t len);
int tcpip_net_flush_tx(void);
int tcpip_net_kick_rx_recovery(void);
int tcpip_net_rx_has_pending(void);
int tcpip_net_rx_peek(const uint8_t** frame_out, uint32_t* len_out, int* was_full_out);
void tcpip_net_rx_release(void);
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
void tcpip_arp_clear_pending_for(uint32_t route_ip);

// ipv4.c
int tcpip_ipv4_tx_begin(uint32_t src_ip, uint32_t dst_ip, uint8_t protocol,
                        uint32_t payload_len, int is_data, TcpipTxBuf* tx);
int tcpip_ipv4_tx_commit(TcpipTxBuf* tx);
int tcpip_ipv4_send_from(uint32_t src_ip, uint32_t dst_ip, uint8_t protocol,
                         const uint8_t* payload, uint32_t len);
int tcpip_ipv4_send(uint32_t dst_ip, uint8_t protocol,
                    const uint8_t* payload, uint32_t len);
void tcpip_ipv4_deliver_payload(uint32_t src_ip, uint32_t dst_ip,
                                uint8_t protocol, const uint8_t* payload,
                                uint32_t len, int trusted_loopback);
void tcpip_ipv4_process(const uint8_t* data, uint32_t len);
int tcpip_drain_loopback(void);

// ipv6.c
void tcpip_ipv6_init(void);
void tcpip_ipv6_select_src(const uint8_t dst_ip6[16], uint8_t src_out[16]);
int tcpip_ipv6_is_own_addr(const uint8_t addr[16]);
int tcpip_ipv6_tx_begin(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        uint8_t next_hdr, uint8_t hop_limit,
                        uint32_t payload_len, int is_data, TcpipTxBuf* tx);
int tcpip_ipv6_tx_commit(TcpipTxBuf* tx);
int tcpip_ipv6_send_from(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                         uint8_t next_hdr, uint8_t hop_limit,
                         const uint8_t* payload, uint32_t len);
void tcpip_ipv6_process(const uint8_t* data, uint32_t len);
int tcpip_drain_loopback6(void);
void tcpip_ndp_timer_tick(uint64_t now);

// udp_dhcp.c
void tcpip_udp_pool_init(void);
void tcpip_udp_slot_free(int slot_idx);
int tcpip_udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                          uint16_t dst_port, const uint8_t* data,
                          uint32_t len);
int tcpip_udp6_send_packet(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           uint16_t src_port, uint16_t dst_port,
                           const uint8_t* data, uint32_t len);
void tcpip_udp_process_ex(uint32_t src_ip, uint32_t dst_ip,
                          const uint8_t* data, uint32_t len,
                          int trusted_loopback);
void tcpip_udp6_process_ex(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           const uint8_t* data, uint32_t len,
                           int trusted_loopback);
void tcpip_udp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len);
void tcpip_udp6_process(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        const uint8_t* data, uint32_t len);
void tcpip_dhcp_build_packet(uint8_t msg_type, uint32_t requested_ip);
void tcpip_dhcp_process(const uint8_t* data, uint32_t len);
void tcpip_dhcp_start(void);
void tcpip_dhcp_timer_tick(uint64_t now);

// tcp.c
void tcpip_tcp_init(void);
uint32_t tcpip_generate_isn(uint32_t local_ip, uint16_t local_port,
                            uint32_t remote_ip, uint16_t remote_port);
uint32_t tcpip_generate_isn6(const uint8_t local_ip6[16], uint16_t local_port,
                             const uint8_t remote_ip6[16], uint16_t remote_port);
uint16_t tcpip_alloc_ephemeral_port(void);
int tcpip_socket_index(const Socket* s);
int tcpip_ensure_send_buf(Socket* s);
int tcpip_ensure_recv_buf(Socket* s);
void tcpip_release_send_buf(Socket* s);
void tcpip_release_recv_buf(Socket* s);
void tcpip_free_sock_bufs(Socket* s);
void tcpip_free_udp_queue(Socket* s);
void tcpip_free_ooo_queue(Socket* s);
void tcpip_tcp_hash_add(Socket* s);
void tcpip_tcp_hash_remove(Socket* s);
void tcpip_socket_init_tcp_cc(Socket* s);
void tcpip_socket_teardown(Socket* s);
void tcpip_remove_from_parent_pending(Socket* child);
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
void tcpip_tcp_send_sock_segment_win(const Socket* s, uint32_t seq, uint32_t ack,
                                     uint8_t flags, const uint8_t* data,
                                     uint16_t data_len, uint16_t window);
void tcpip_tcp_send_sock_ack(Socket* s);
void tcpip_tcp_send_sock_rst(const Socket* s, uint32_t seq);
void tcpip_tcp_send_rst(uint32_t src_ip, uint32_t dst_ip,
                        uint16_t src_port, uint16_t dst_port,
                        uint32_t seq);
void tcpip_tcp_send_rst_ack(uint32_t src_ip, uint32_t dst_ip,
                            uint16_t src_port, uint16_t dst_port,
                            uint32_t seq, uint32_t ack);
void tcpip_tcp_transmit_ex(Socket* s, int allow_tail_flush);
void tcpip_tcp_transmit(Socket* s);
int tcpip_tcp_resume_stalled(void);
void tcpip_tcp_retransmit_una(Socket* s);
void tcpip_tcp_send_zwp(Socket* s);
void tcpip_tcp_sack_clear(Socket* s);
uint32_t tcpip_socket_ready_mask(const Socket* s);
void tcpip_tcp_process_ex(uint32_t src_ip, uint32_t dst_ip,
                          const uint8_t* data, uint32_t len,
                          int trusted_loopback);
void tcpip_tcp6_process_ex(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           const uint8_t* data, uint32_t len,
                           int trusted_loopback);
void tcpip_tcp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len);
void tcpip_tcp6_process(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        const uint8_t* data, uint32_t len);
void tcpip_tcp_flush_acks(uint64_t now, int force_all);

// ipc.c
void tcpip_grant_port22(uint32_t caller_tid);
void tcpip_handle_request(IpcMessage* msg);

// rendezvous.c
int64_t tcpip_rendezvous_register(uint32_t owner_tgid, uint64_t lo,
                                  uint64_t hi, uint32_t handle);
int64_t tcpip_rendezvous_lookup(uint64_t lo, uint64_t hi, uint32_t* dup_out);
int64_t tcpip_rendezvous_unregister(uint32_t caller_tgid, uint64_t lo,
                                    uint64_t hi);
