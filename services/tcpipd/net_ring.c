#include "tcpipd_internal.h"

#define TCPIP_PID_EVENTS_MAX 32U
#define TCPIP_PROC_SCAN_MAX  512U

typedef struct {
    uint32_t tgid;
    uint32_t event_h;
} TcpipPidEvent;

static TcpipPidEvent g_pid_events[TCPIP_PID_EVENTS_MAX];
static NevaProcInfoExV1 g_proc_scratch[TCPIP_PROC_SCAN_MAX];
static uint64_t g_rand_counter = 1U;
static int g_tx_pending = 0;

uint64_t tcpip_uptime_ms(void) {
    return g_system_h ? sys_rpc(g_system_h, SYSTEM_RPC_UPTIME, 0, 0) : 0;
}

// ============================================================================
// SipHash-2-4 & Boot Entropy
// ============================================================================

static inline uint64_t rotl64(uint64_t x, unsigned int b) {
    return (x << b) | (x >> (64U - b));
}

static inline uint64_t read_le64(const uint8_t* p) {
    return ((uint64_t)p[0])
         | ((uint64_t)p[1] << 8)
         | ((uint64_t)p[2] << 16)
         | ((uint64_t)p[3] << 24)
         | ((uint64_t)p[4] << 32)
         | ((uint64_t)p[5] << 40)
         | ((uint64_t)p[6] << 48)
         | ((uint64_t)p[7] << 56);
}

#define SIPROUND(v0, v1, v2, v3) do { \
    (v0) += (v1); (v1) = rotl64((v1), 13); (v1) ^= (v0); (v0) = rotl64((v0), 32); \
    (v2) += (v3); (v3) = rotl64((v3), 16); (v3) ^= (v2); \
    (v0) += (v3); (v3) = rotl64((v3), 21); (v3) ^= (v0); \
    (v2) += (v1); (v1) = rotl64((v1), 17); (v1) ^= (v2); (v2) = rotl64((v2), 32); \
} while (0)

uint64_t tcpip_siphash24(const uint8_t key[16], const uint8_t* data, size_t len) {
    uint64_t k0 = read_le64(key);
    uint64_t k1 = read_le64(key + 8);
    uint64_t v0 = 0x736F6D6570736575ULL ^ k0;
    uint64_t v1 = 0x646F72616E646F6DULL ^ k1;
    uint64_t v2 = 0x6C7967656E657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;

    size_t blocks = len / 8U;
    for (size_t i = 0; i < blocks; i++) {
        uint64_t m = read_le64(data + i * 8U);
        v3 ^= m;
        SIPROUND(v0, v1, v2, v3);
        SIPROUND(v0, v1, v2, v3);
        v0 ^= m;
    }

    uint64_t b = ((uint64_t)len & 0xFFULL) << 56;
    const uint8_t* tail = data + blocks * 8U;
    size_t rem = len & 7U;
    for (size_t i = 0; i < rem; i++) {
        b |= (uint64_t)tail[i] << (i * 8U);
    }

    v3 ^= b;
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    v0 ^= b;

    v2 ^= 0xFFULL;
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    return v0 ^ v1 ^ v2 ^ v3;
}

void tcpip_init_entropy(void) {
    uint64_t seed[2] = { 0, 0 };
    int64_t got = g_system_h
        ? (int64_t)sys_rpc(g_system_h, SYSTEM_RPC_ENTROPY,
                           (uint64_t)(uintptr_t)seed, sizeof(seed))
        : -1;
    if (got != (int64_t)sizeof(seed) || (seed[0] == 0 && seed[1] == 0)) {
        uint64_t r0 = g_system_h ? sys_rpc(g_system_h, SYSTEM_RPC_RANDOM, 0, 0) : 0;
        uint64_t r1 = g_system_h ? sys_rpc(g_system_h, SYSTEM_RPC_COUNTER_TICKS, 0, 0) : 0;
        uint64_t up = tcpip_uptime_ms();
        seed[0] = r0 ^ (up * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)g_my_pid << 32);
        seed[1] = r1 ^ ((uint64_t)g_mac[0] << 40) ^ ((uint64_t)g_mac[1] << 32)
                ^ ((uint64_t)g_mac[2] << 24) ^ ((uint64_t)g_mac[3] << 16)
                ^ ((uint64_t)g_mac[4] << 8) ^ (uint64_t)g_mac[5]
                ^ 0xD1B54A32D192ED03ULL;
        if (seed[0] == 0 && seed[1] == 0) {
            seed[0] = 0x53494C544E455431ULL;
            seed[1] = 0xA0761D6478BD642FULL;
        }
    }
    g_net_secret[0] = seed[0];
    g_net_secret[1] = seed[1];
}

uint32_t tcpip_random_u32(void) {
    uint32_t val = 0;
    if (g_system_h) {
        int64_t got = (int64_t)sys_rpc(
            g_system_h, SYSTEM_RPC_ENTROPY,
            (uint64_t)(uintptr_t)&val, sizeof(val));
        if (got == (int64_t)sizeof(val)) return val;
    }
    uint64_t in[2];
    in[0] = g_rand_counter++;
    in[1] = tcpip_uptime_ms() ^ ((uint64_t)g_my_pid << 32);
    uint64_t h = tcpip_siphash24((const uint8_t*)g_net_secret,
                                 (const uint8_t*)in, sizeof(in));
    return (uint32_t)(h ^ (h >> 32));
}

// ============================================================================
// Process Identity & Ownership Inspection
// ============================================================================

static size_t query_proc_list(void) {
    if (!g_system_h) return 0;
    int64_t count = (int64_t)sys_rpc(
        g_system_h, SYSTEM_RPC_PROC_LIST_EX,
        (uint64_t)(uintptr_t)g_proc_scratch, sizeof(g_proc_scratch));
    if (count <= 0) return 0;
    if ((size_t)count > TCPIP_PROC_SCAN_MAX) return TCPIP_PROC_SCAN_MAX;
    return (size_t)count;
}

int tcpip_lookup_caller(uint32_t tid, TcpipCallerInfo* out) {
    if (!out || tid == 0) return -1;
    size_t count = query_proc_list();
    for (size_t i = 0; i < count; i++) {
        if (g_proc_scratch[i].pid == tid) {
            out->tid = g_proc_scratch[i].pid;
            out->tgid = g_proc_scratch[i].tgid ? g_proc_scratch[i].tgid : g_proc_scratch[i].pid;
            out->parent_pid = g_proc_scratch[i].parent_pid;
            out->uid = g_proc_scratch[i].uid;
            out->gid = g_proc_scratch[i].gid;
            out->start_time_ns = g_proc_scratch[i].start_time_ns;
            if (out->tgid != out->tid) {
                for (size_t j = 0; j < count; j++) {
                    if (g_proc_scratch[j].pid == out->tgid) {
                        out->start_time_ns = g_proc_scratch[j].start_time_ns;
                        break;
                    }
                }
            }
            return 0;
        }
    }
    return -1;
}

static int owner_list_contains(const uint32_t* owners, uint8_t owner_count,
                               uint32_t tgid) {
    for (uint8_t i = 0; i < owner_count; i++) {
        if (owners[i] == tgid) return 1;
    }
    return 0;
}

int tcpip_is_descendant_of_owners(uint32_t caller_tid,
                                  const uint32_t* owners,
                                  uint8_t owner_count,
                                  uint32_t* out_tgid) {
    if (caller_tid == 0 || !owners || owner_count == 0) return 0;
    size_t count = query_proc_list();
    const NevaProcInfoExV1* caller = NULL;
    for (size_t i = 0; i < count; i++) {
        if (g_proc_scratch[i].pid == caller_tid) {
            caller = &g_proc_scratch[i];
            break;
        }
    }
    if (!caller) return 0;
    uint32_t caller_tgid = caller->tgid ? caller->tgid : caller->pid;
    if (out_tgid) *out_tgid = caller_tgid;
    if (owner_list_contains(owners, owner_count, caller_tgid)) {
        return 1;
    }

    uint32_t cur_ppid = caller->parent_pid;
    for (int depth = 0; depth < 8 && cur_ppid != 0; depth++) {
        if (owner_list_contains(owners, owner_count, cur_ppid)) {
            return 1;
        }
        if (cur_ppid <= 1U) break;
        uint32_t next_ppid = 0;
        for (size_t i = 0; i < count; i++) {
            uint32_t etgid = g_proc_scratch[i].tgid
                ? g_proc_scratch[i].tgid : g_proc_scratch[i].pid;
            if (g_proc_scratch[i].pid == cur_ppid || etgid == cur_ppid) {
                if (owner_list_contains(owners, owner_count, etgid)) return 1;
                next_ppid = g_proc_scratch[i].parent_pid;
                break;
            }
        }
        if (next_ppid == cur_ppid) break;
        cur_ppid = next_ppid;
    }
    return 0;
}

// ============================================================================
// Per-Socket and Per-Process State Wait Events (PERF-NET-04)
// ============================================================================

void tcpip_notify_state(void) {
    if (g_state_event) {
        (void)sys_event_signal(g_state_event, 64);
        (void)sys_handle_close(g_state_event);
        g_state_event = 0;
    }
}

static void notify_tgid_event(uint32_t tgid) {
    if (tgid == 0) return;
    for (uint32_t i = 0; i < TCPIP_PID_EVENTS_MAX; i++) {
        if (g_pid_events[i].tgid == tgid && g_pid_events[i].event_h != 0) {
            (void)sys_event_signal(g_pid_events[i].event_h, 64);
            (void)sys_handle_close(g_pid_events[i].event_h);
            g_pid_events[i].tgid = 0;
            g_pid_events[i].event_h = 0;
        }
    }
}

void tcpip_notify_socket(Socket* s) {
    if (!s) {
        tcpip_notify_state();
        return;
    }
    if (s->state_event) {
        (void)sys_event_signal(s->state_event, 64);
        (void)sys_handle_close(s->state_event);
        s->state_event = 0;
    }
    if (s->owner_tgid) {
        notify_tgid_event(s->owner_tgid);
    }
    for (uint8_t i = 0; i < s->owner_count && i < SOCKET_MAX_OWNERS; i++) {
        if (s->owners[i] != 0 && s->owners[i] != s->owner_tgid) {
            notify_tgid_event(s->owners[i]);
        }
    }
    if (s->parent_idx >= 0 && s->parent_idx < MAX_SOCKETS) {
        Socket* parent = &g_sockets[s->parent_idx];
        if (parent != s && parent->active && parent->tcp_state == TCP_LISTEN) {
            tcpip_notify_socket(parent);
        }
    }
    // Only wake fallback global event if overflow callers are waiting on it.
    tcpip_notify_state();
}

uint32_t tcpip_dup_socket_event(Socket* s) {
    if (!s) return 0;
    if (!s->state_event) {
        int64_t ev = sys_event_create(0, 64);
        if (ev <= 0 || ev > UINT32_MAX) return 0;
        s->state_event = (uint32_t)ev;
    }
    return sys_handle_dup(s->state_event,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
}

void tcpip_close_socket_event(Socket* s) {
    if (s && s->state_event) {
        (void)sys_event_signal(s->state_event, 64);
        (void)sys_handle_close(s->state_event);
        s->state_event = 0;
    }
}

uint32_t tcpip_dup_pid_event(uint32_t tgid) {
    if (tgid != 0) {
        int free_slot = -1;
        for (uint32_t i = 0; i < TCPIP_PID_EVENTS_MAX; i++) {
            if (g_pid_events[i].tgid == tgid && g_pid_events[i].event_h != 0) {
                return sys_handle_dup(g_pid_events[i].event_h,
                                      HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
            }
            if (g_pid_events[i].event_h == 0 && free_slot < 0) {
                free_slot = (int)i;
            }
        }
        if (free_slot >= 0) {
            int64_t ev = sys_event_create(0, 64);
            if (ev <= 0 || ev > UINT32_MAX) return 0;
            g_pid_events[free_slot].tgid = tgid;
            g_pid_events[free_slot].event_h = (uint32_t)ev;
            return sys_handle_dup((uint32_t)ev,
                                  HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
        }
    }
    if (!g_state_event) {
        int64_t ev = sys_event_create(0, 64);
        if (ev <= 0 || ev > UINT32_MAX) return 0;
        g_state_event = (uint32_t)ev;
    }
    return sys_handle_dup(g_state_event,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
}

// ============================================================================
// Word-Folded Internet Checksum (PERF-NET-06)
// ============================================================================

void tcpip_checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len) {
    uint64_t acc = 0;
    while (len >= 8U) {
        uint64_t w;
        memcpy(&w, data, sizeof(w));
        acc += w;
        if (acc < w) acc++;
        data += 8;
        len -= 8;
    }
    if (len >= 4U) {
        uint32_t w32;
        memcpy(&w32, data, sizeof(w32));
        uint64_t add = (uint64_t)w32;
        acc += add;
        if (acc < add) acc++;
        data += 4;
        len -= 4;
    }
    if (len >= 2U) {
        uint16_t w16;
        memcpy(&w16, data, sizeof(w16));
        uint64_t add = (uint64_t)w16;
        acc += add;
        if (acc < add) acc++;
        data += 2;
        len -= 2;
    }
    // Fold 64 -> 32 -> 16 in ones'-complement arithmetic.
    acc = (acc & 0xFFFFFFFFULL) + (acc >> 32);
    while (acc >> 16) {
        acc = (acc & 0xFFFFULL) + (acc >> 16);
    }
    uint16_t folded = (uint16_t)acc;
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    folded = htons(folded);
#endif
    *sum += (uint32_t)folded;
    if (len == 1U) {
        *sum += (uint32_t)data[0] << 8;
    }
}

uint16_t tcpip_compute_checksum(const uint8_t* data, uint32_t len) {
    uint32_t sum = 0;
    tcpip_checksum_accum(&sum, data, len);
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)~sum;
}

// ============================================================================
// Packet Ring Transport with Batched TX Kicks & Safe RX Recovery
// ============================================================================

int tcpip_net_flush_tx(void) {
    if (!g_net_ring || !g_tx_pending) return 0;
    g_tx_pending = 0;
    neva_memory_barrier();
    NevaServiceResult kicked = sys_service_call(
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    neva_memory_barrier();
    return kicked.status == NEVA_STATUS_OK ? 0 : -1;
}

uint8_t* tcpip_net_tx_acquire(uint32_t len, uint32_t* slot_out) {
    if (!g_net_ring || !slot_out || len == 0 || len > NEVA_PACKET_BYTES_MAX
        || g_net_ring->magic != NEVA_PACKET_RING_MAGIC) {
        return NULL;
    }
    if (g_net_ring->tx_producer - g_net_ring->tx_consumer >= NEVA_PACKET_RING_DEPTH) {
        (void)tcpip_net_flush_tx();
        if (g_net_ring->tx_producer - g_net_ring->tx_consumer >= NEVA_PACKET_RING_DEPTH) {
            return NULL;
        }
    }
    uint32_t slot = g_net_ring->tx_producer % NEVA_PACKET_RING_DEPTH;
    *slot_out = slot;
    return (uint8_t*)g_net_ring + neva_packet_tx_data_offset(slot);
}

int tcpip_net_tx_commit(uint32_t slot, uint32_t len) {
    if (!g_net_ring || len == 0 || len > NEVA_PACKET_BYTES_MAX
        || slot >= NEVA_PACKET_RING_DEPTH) {
        return -1;
    }
    uint32_t offset = neva_packet_tx_data_offset(slot);
    NevaPacketDescriptorV1* descriptors =
        (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring));
    descriptors[slot] = (NevaPacketDescriptorV1){
        .packet_id = g_net_packet_id++,
        .length = (uint16_t)len,
        .flags = NEVA_PACKET_FLAG_TX,
        .data_offset = offset,
    };
    if (g_net_packet_id == 0) g_net_packet_id = 1;
    neva_memory_barrier();
    g_net_ring->tx_producer++;
    g_tx_pending = 1;
    if (g_net_ring->tx_producer - g_net_ring->tx_consumer >= (NEVA_PACKET_RING_DEPTH / 2U)) {
        return tcpip_net_flush_tx();
    }
    return 0;
}

int tcpip_net_send(const uint8_t* frame, uint32_t len) {
    if (!frame) return -1;
    uint32_t slot = 0;
    uint8_t* dst = tcpip_net_tx_acquire(len, &slot);
    if (!dst) return -1;
    memcpy(dst, frame, len);
    return tcpip_net_tx_commit(slot, len);
}

int tcpip_net_recv(uint8_t* buf, uint32_t size) {
    if (!g_net_ring || !buf || size == 0) return -1;
    if (g_net_ring->rx_consumer == g_net_ring->rx_producer) {
        (void)sys_service_call(g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0,
                               NEVA_DEADLINE_INFINITE);
    }
    neva_memory_barrier();
    while (g_net_ring->rx_consumer != g_net_ring->rx_producer) {
        uint32_t slot = g_net_ring->rx_consumer % NEVA_PACKET_RING_DEPTH;
        NevaPacketDescriptorV1* descriptors =
            (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring))
            + NEVA_PACKET_RING_DEPTH;
        NevaPacketDescriptorV1 descriptor = descriptors[slot];
        if (descriptor.flags != NEVA_PACKET_FLAG_RX || descriptor.length == 0
            || descriptor.length > NEVA_PACKET_BYTES_MAX
            || descriptor.length > size
            || descriptor.data_offset != neva_packet_rx_data_offset(slot)) {
            // Advance past malformed descriptor so RX never wedges permanently.
            neva_memory_barrier();
            g_net_ring->rx_consumer++;
            neva_log_warn("tcpipd: dropped malformed RX ring descriptor");
            continue;
        }
        memcpy(buf, (uint8_t*)g_net_ring + descriptor.data_offset, descriptor.length);
        neva_memory_barrier();
        g_net_ring->rx_consumer++;
        return (int)descriptor.length;
    }
    return 0;
}

int tcpip_net_open_ring(void) {
    NevaNetDriverInfoV1 info;
    NevaServiceResult queried = sys_service_call(
        g_net_h, NET_DRIVER_RPC_QUERY, (uint64_t)(uintptr_t)&info, 0, 0,
        sizeof(info), NEVA_DEADLINE_INFINITE);
    if (queried.status != NEVA_STATUS_OK
        || info.magic != NEVA_NET_DRIVER_INFO_MAGIC
        || info.maximum_packet_bytes != NEVA_PACKET_BYTES_MAX) {
        return -1;
    }
    memcpy(g_mac, info.mac, sizeof(g_mac));
    g_net_ring_h = sys_shm_create(NEVA_PACKET_RING_BYTES);
    int64_t event = sys_event_create(0, 1);
    if (!g_net_ring_h || event <= 0 || event > UINT32_MAX) return -1;
    g_net_event_h = (uint32_t)event;
    g_net_ring = (NevaPacketRingHeaderV1*)sys_shm_map(g_net_ring_h);
    uint32_t ring_transfer = sys_handle_dup(
        g_net_ring_h, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    uint32_t event_transfer = sys_handle_dup(
        g_net_event_h, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    NevaPacketRingOpenV1 open = {
        .magic = NEVA_PACKET_RING_OPEN_MAGIC,
        .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
        .size = sizeof(open),
        .ring_handle = ring_transfer,
        .event_handle = event_transfer,
        .queue_depth = NEVA_PACKET_RING_DEPTH,
        .maximum_packet_bytes = NEVA_PACKET_BYTES_MAX,
        .expected_generation = info.reset_generation,
    };
    NevaServiceResult opened = sys_service_call_pair(
        g_net_h, NET_DRIVER_RPC_OPEN_RING, (uint64_t)(uintptr_t)&open, 0,
        ring_transfer, event_transfer, sizeof(open), NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(ring_transfer);
    (void)sys_handle_close(event_transfer);
    return g_net_ring && g_net_ring != NEVA_MAP_FAILED
            && opened.status == NEVA_STATUS_OK
        ? 0 : -1;
}
