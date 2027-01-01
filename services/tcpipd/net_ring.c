#include "tcpipd_internal.h"

#define TCPIP_PID_EVENTS_MAX  128U
#define TCPIP_PROC_CACHE_SETS 32U
#define TCPIP_PROC_CACHE_MASK (TCPIP_PROC_CACHE_SETS - 1U)

typedef struct {
    uint32_t tgid;
    uint32_t event_h;
    uint64_t last_used_ms;
} TcpipPidEvent;

typedef struct {
    uint8_t         valid;
    uint32_t        tid;
    uint64_t        cached_ms;
    TcpipCallerInfo info;
} TcpipProcCacheWay;

typedef struct {
    TcpipProcCacheWay ways[2];
    uint8_t           next_victim;
} TcpipProcCacheSet;

static TcpipPidEvent     g_pid_events[TCPIP_PID_EVENTS_MAX];
static TcpipProcCacheSet g_proc_cache[TCPIP_PROC_CACHE_SETS];

static uint64_t g_rand_counter = 1U;
static int      g_tx_pending = 0;
static uint32_t g_tx_producer = 0;
static uint32_t g_rx_consumer = 0;

static uint64_t g_notify_mask[SOCK_MASK_WORDS];
static int      g_notify_batch_depth = 0;

// ============================================================================
// Per-Turn Monotonic Timestamp Cache (SILT-H30, Hard Rule #2 Compliant)
// ============================================================================

uint64_t tcpip_refresh_now_ms(void) {
    if (!g_system_h) return g_now_ms;
    uint64_t now = sys_rpc(g_system_h, SYSTEM_RPC_UPTIME, 0, 0);
    if (now >= g_now_ms) g_now_ms = now;
    return g_now_ms;
}

uint64_t tcpip_uptime_ms(void) {
    if (g_now_ms != 0) return g_now_ms;
    return tcpip_refresh_now_ms();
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
// Process Identity Cache & Ownership Inspection (SILT-C16)
// ============================================================================

static inline uint32_t proc_cache_set_idx(uint32_t tid) {
    return ((tid * 2654435761U) >> 27) & TCPIP_PROC_CACHE_MASK;
}

static void proc_cache_put(const TcpipCallerInfo* info, uint64_t now) {
    if (!info || info->tid == 0) return;
    TcpipProcCacheSet* set = &g_proc_cache[proc_cache_set_idx(info->tid)];
    for (int w = 0; w < 2; w++) {
        if (set->ways[w].valid && set->ways[w].tid == info->tid) {
            set->ways[w].info = *info;
            set->ways[w].cached_ms = now;
            return;
        }
    }
    int victim = -1;
    for (int w = 0; w < 2; w++) {
        if (!set->ways[w].valid) {
            victim = w;
            break;
        }
    }
    if (victim < 0) {
        victim = set->next_victim & 1U;
        set->next_victim ^= 1U;
    }
    set->ways[victim].valid = 1;
    set->ways[victim].tid = info->tid;
    set->ways[victim].cached_ms = now;
    set->ways[victim].info = *info;
}

static int proc_cache_get(uint32_t tid, uint64_t now, TcpipCallerInfo* out) {
    if (tid == 0) return 0;
    TcpipProcCacheSet* set = &g_proc_cache[proc_cache_set_idx(tid)];
    for (int w = 0; w < 2; w++) {
        TcpipProcCacheWay* way = &set->ways[w];
        if (!way->valid || way->tid != tid) continue;
        if (now >= way->cached_ms
            && (now - way->cached_ms) <= TCPIP_PROC_CACHE_TTL_MS) {
            *out = way->info;
            return 1;
        }
        way->valid = 0;
    }
    return 0;
}

void tcpip_proc_cache_invalidate(uint32_t tid) {
    if (tid == 0) return;
    TcpipProcCacheSet* set = &g_proc_cache[proc_cache_set_idx(tid)];
    for (int w = 0; w < 2; w++) {
        if (set->ways[w].valid && set->ways[w].tid == tid) {
            set->ways[w].valid = 0;
        }
    }
}

static int query_proc_single(uint32_t pid, NevaProcInfoSingleV1* out) {
    if (!g_system_h || !out || pid == 0) return -1;
    NevaProcInfoSingleV1 info = { 0 };
    int64_t rc = (int64_t)sys_rpc5(
        g_system_h, SYSTEM_RPC_PROC_INFO_SINGLE,
        (uint64_t)(uintptr_t)&info, sizeof(info), (uint64_t)pid);
    if (rc != NEVA_STATUS_OK
        || info.magic != NEVA_PROC_INFO_SINGLE_MAGIC
        || info.version != NEVA_PROC_INFO_SINGLE_VERSION
        || info.size != sizeof(info)
        || info.pid != pid) {
        return -1;
    }
    *out = info;
    return 0;
}

int tcpip_lookup_caller_fresh(uint32_t tid, TcpipCallerInfo* out) {
    if (!out || tid == 0) return -1;
    uint64_t now = tcpip_uptime_ms();
    NevaProcInfoSingleV1 single;
    if (query_proc_single(tid, &single) != 0) {
        return -1;
    }
    uint32_t tgid = single.tgid ? single.tgid : single.pid;
    uint32_t parent_pid = single.parent_pid;
    uint64_t start_ns = single.start_time_ns;

    // For non-leader worker threads, resolve the thread-group leader's
    // start_time_ns (and parent_pid if unset on sibling) so tcpip.sshd
    // {tgid, start_time_ns} grants and descendant checks stay exact.
    if (tgid != single.pid) {
        NevaProcInfoSingleV1 leader;
        if (query_proc_single(tgid, &leader) == 0) {
            start_ns = leader.start_time_ns;
            if (parent_pid == 0) parent_pid = leader.parent_pid;
            TcpipCallerInfo leader_info = {
                .tid = leader.pid,
                .tgid = leader.tgid ? leader.tgid : leader.pid,
                .parent_pid = leader.parent_pid,
                .uid = leader.euid,
                .gid = leader.egid,
                .start_time_ns = leader.start_time_ns,
            };
            proc_cache_put(&leader_info, now);
        }
    }

    // Preserve SN-NET-01 effective-UID semantics (euid/egid).
    TcpipCallerInfo info = {
        .tid = single.pid,
        .tgid = tgid,
        .parent_pid = parent_pid,
        .uid = single.euid,
        .gid = single.egid,
        .start_time_ns = start_ns,
    };
    proc_cache_put(&info, now);
    *out = info;
    return 0;
}

int tcpip_lookup_caller_ex(uint32_t tid, TcpipCallerInfo* out, int* from_cache_out) {
    if (from_cache_out) *from_cache_out = 0;
    if (!out || tid == 0) return -1;
    uint64_t now = tcpip_uptime_ms();
    if (proc_cache_get(tid, now, out)) {
        if (from_cache_out) *from_cache_out = 1;
        return 0;
    }
    return tcpip_lookup_caller_fresh(tid, out);
}

int tcpip_lookup_caller(uint32_t tid, TcpipCallerInfo* out) {
    return tcpip_lookup_caller_ex(tid, out, NULL);
}

static int owner_list_contains(const uint32_t* owners, uint8_t owner_count,
                               uint32_t tgid) {
    for (uint8_t i = 0; i < owner_count; i++) {
        if (owners[i] == tgid) return 1;
    }
    return 0;
}

int tcpip_is_descendant_of_owners_info(const TcpipCallerInfo* caller,
                                       const uint32_t* owners,
                                       uint8_t owner_count,
                                       uint32_t* out_tgid) {
    if (!caller || caller->tid == 0 || !owners || owner_count == 0) return 0;
    uint32_t caller_tgid = caller->tgid ? caller->tgid : caller->tid;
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
        NevaProcInfoSingleV1 anc;
        if (query_proc_single(cur_ppid, &anc) != 0) {
            break;
        }
        uint32_t anc_tgid = anc.tgid ? anc.tgid : anc.pid;
        if (owner_list_contains(owners, owner_count, anc_tgid)) {
            return 1;
        }
        if (anc.parent_pid == cur_ppid) break;
        cur_ppid = anc.parent_pid;
    }
    return 0;
}

int tcpip_is_descendant_of_owners(uint32_t caller_tid,
                                  const uint32_t* owners,
                                  uint8_t owner_count,
                                  uint32_t* out_tgid) {
    if (caller_tid == 0 || !owners || owner_count == 0) return 0;
    TcpipCallerInfo caller;
    if (tcpip_lookup_caller_fresh(caller_tid, &caller) != 0) {
        return 0;
    }
    return tcpip_is_descendant_of_owners_info(&caller, owners, owner_count, out_tgid);
}

// ============================================================================
// Persistent Per-Socket / Per-Process Wait Events & Coalesced Notify (SILT-H31)
// ============================================================================

static int tgid_has_active_sockets(uint32_t tgid) {
    if (tgid == 0) return 0;
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            const Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active) continue;
            if (s->owner_tgid == tgid) return 1;
            for (uint8_t i = 0; i < s->owner_count && i < SOCKET_MAX_OWNERS; i++) {
                if (s->owners[i] == tgid) return 1;
            }
        }
    }
    return 0;
}

void tcpip_reap_pid_event_if_unused(uint32_t tgid) {
    if (tgid == 0) return;
    for (uint32_t i = 0; i < TCPIP_PID_EVENTS_MAX; i++) {
        if (g_pid_events[i].tgid == tgid && g_pid_events[i].event_h != 0) {
            if (!tgid_has_active_sockets(tgid)) {
                (void)sys_event_signal(g_pid_events[i].event_h, 1);
                (void)sys_handle_close(g_pid_events[i].event_h);
                g_pid_events[i].tgid = 0;
                g_pid_events[i].event_h = 0;
                g_pid_events[i].last_used_ms = 0;
            }
            return;
        }
    }
}

void tcpip_notify_state(void) {
    if (g_state_event) {
        (void)sys_event_signal(g_state_event, 1);
    }
}

static void notify_tgid_event(uint32_t tgid) {
    if (tgid == 0) return;
    for (uint32_t i = 0; i < TCPIP_PID_EVENTS_MAX; i++) {
        if (g_pid_events[i].tgid == tgid && g_pid_events[i].event_h != 0) {
            // Persistent max=1 event: wakes all wait_any waiters and caps unread
            // count at 1 without destroy/recreate churn (OVERFLOW = already set).
            (void)sys_event_signal(g_pid_events[i].event_h, 1);
            return;
        }
    }
}

static void notify_tgid_dedup(uint32_t tgid, uint32_t* seen, uint32_t* seen_count,
                              uint32_t seen_cap) {
    if (tgid == 0) return;
    for (uint32_t i = 0; i < *seen_count; i++) {
        if (seen[i] == tgid) return;
    }
    if (*seen_count < seen_cap) {
        seen[(*seen_count)++] = tgid;
    }
    notify_tgid_event(tgid);
}

void tcpip_notify_begin_batch(void) {
    g_notify_batch_depth++;
}

void tcpip_notify_flush_batch(void) {
    if (g_notify_batch_depth > 0) g_notify_batch_depth--;
    if (g_notify_batch_depth > 0) return;
    if (!tcpip_mask_any(g_notify_mask)) return;

    uint32_t seen_tgids[32];
    uint32_t seen_count = 0;
    int any_notified = 0;

    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_notify_mask[word];
        g_notify_mask[word] = 0;
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active) continue;
            any_notified = 1;
            if (s->state_event) {
                (void)sys_event_signal(s->state_event, 1);
            }
            if (s->owner_tgid) {
                notify_tgid_dedup(s->owner_tgid, seen_tgids, &seen_count, 32U);
            }
            for (uint8_t i = 0; i < s->owner_count && i < SOCKET_MAX_OWNERS; i++) {
                if (s->owners[i] != 0 && s->owners[i] != s->owner_tgid) {
                    notify_tgid_dedup(s->owners[i], seen_tgids, &seen_count, 32U);
                }
            }
        }
    }
    if (any_notified && g_state_event) {
        (void)sys_event_signal(g_state_event, 1);
    }
}

void tcpip_notify_socket_now(Socket* s) {
    if (!s) {
        tcpip_notify_state();
        return;
    }
    int idx = tcpip_socket_index(s);
    tcpip_mask_clear(g_notify_mask, idx);
    if (s->state_event) {
        (void)sys_event_signal(s->state_event, 1);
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
            tcpip_notify_socket_now(parent);
        }
    }
    if (g_state_event) {
        (void)sys_event_signal(g_state_event, 1);
    }
}

void tcpip_notify_socket(Socket* s) {
    if (!s) {
        tcpip_notify_state();
        return;
    }
    if (g_notify_batch_depth > 0) {
        int idx = tcpip_socket_index(s);
        tcpip_mask_set(g_notify_mask, idx);
        if (s->parent_idx >= 0 && s->parent_idx < MAX_SOCKETS) {
            Socket* parent = &g_sockets[s->parent_idx];
            if (parent != s && parent->active && parent->tcp_state == TCP_LISTEN) {
                tcpip_mask_set(g_notify_mask, s->parent_idx);
            }
        }
        return;
    }
    tcpip_notify_socket_now(s);
}

uint32_t tcpip_dup_socket_event(Socket* s) {
    if (!s) return 0;
    if (!s->state_event) {
        int64_t ev = sys_event_create(0, 1);
        if (ev <= 0 || ev > UINT32_MAX) return 0;
        s->state_event = (uint32_t)ev;
    }
    return sys_handle_dup(s->state_event,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
}

void tcpip_close_socket_event(Socket* s) {
    if (s && s->state_event) {
        (void)sys_event_signal(s->state_event, 1);
        (void)sys_handle_close(s->state_event);
        s->state_event = 0;
    }
}

uint32_t tcpip_dup_pid_event(uint32_t tgid) {
    uint64_t now = tcpip_uptime_ms();
    if (tgid != 0) {
        int free_slot = -1;
        for (uint32_t i = 0; i < TCPIP_PID_EVENTS_MAX; i++) {
            if (g_pid_events[i].tgid == tgid && g_pid_events[i].event_h != 0) {
                g_pid_events[i].last_used_ms = now;
                return sys_handle_dup(g_pid_events[i].event_h,
                                      HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
            }
            if (g_pid_events[i].event_h == 0 && free_slot < 0) {
                free_slot = (int)i;
            }
        }
        if (free_slot < 0) {
            // Reclaim dead/socketless process event slots first, else LRU.
            int unused_victim = -1;
            uint64_t unused_oldest = UINT64_MAX;
            int lru_victim = 0;
            uint64_t lru_oldest = UINT64_MAX;
            for (uint32_t i = 0; i < TCPIP_PID_EVENTS_MAX; i++) {
                if (g_pid_events[i].last_used_ms < lru_oldest) {
                    lru_oldest = g_pid_events[i].last_used_ms;
                    lru_victim = (int)i;
                }
                if (!tgid_has_active_sockets(g_pid_events[i].tgid)
                    && g_pid_events[i].last_used_ms < unused_oldest) {
                    unused_oldest = g_pid_events[i].last_used_ms;
                    unused_victim = (int)i;
                }
            }
            free_slot = unused_victim >= 0 ? unused_victim : lru_victim;
            if (g_pid_events[free_slot].event_h != 0) {
                (void)sys_event_signal(g_pid_events[free_slot].event_h, 1);
                (void)sys_handle_close(g_pid_events[free_slot].event_h);
                g_pid_events[free_slot].event_h = 0;
                g_pid_events[free_slot].tgid = 0;
            }
        }
        int64_t ev = sys_event_create(0, 1);
        if (ev <= 0 || ev > UINT32_MAX) return 0;
        g_pid_events[free_slot].tgid = tgid;
        g_pid_events[free_slot].event_h = (uint32_t)ev;
        g_pid_events[free_slot].last_used_ms = now;
        return sys_handle_dup((uint32_t)ev,
                              HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    }
    if (!g_state_event) {
        int64_t ev = sys_event_create(0, 1);
        if (ev <= 0 || ev > UINT32_MAX) return 0;
        g_state_event = (uint32_t)ev;
    }
    return sys_handle_dup(g_state_event,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
}

// ============================================================================
// Word-Folded Branchless Internet Checksum (SILT-H29)
// ============================================================================

void tcpip_checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len) {
    if (!sum || !data || len == 0) return;
    uint64_t acc = net_csum_accum_raw(data, len);
    acc = (acc & 0xFFFFFFFFULL) + (acc >> 32);
    uint32_t s = (uint32_t)(acc & 0xFFFFFFFFULL) + (uint32_t)(acc >> 32);
    s = (s & 0xFFFFU) + (s >> 16);
    s = (s & 0xFFFFU) + (s >> 16);
    uint16_t folded = (uint16_t)s;
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    folded = htons(folded);
#endif
    *sum += (uint32_t)folded;
}

uint16_t tcpip_compute_checksum(const uint8_t* data, uint32_t len) {
    return net_csum_fold(net_csum_accum_raw(data, len));
}

// ============================================================================
// Lock-Free Packet Ring Transport with Coalesced TX Kicks (SILT-C15 / H28)
// ============================================================================

int tcpip_net_flush_tx(void) {
    if (!g_net_ring || !g_tx_pending) return 0;
    g_tx_pending = 0;
    NevaServiceResult kicked = sys_service_call(
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    return kicked.status == NEVA_STATUS_OK ? 0 : -1;
}

int tcpip_net_kick_rx_recovery(void) {
    if (!g_net_ring || !g_net_h) return 0;
    // NET_DRIVER_RPC_KICK drains both TX and RX inside drv-virtio-net.
    g_tx_pending = 0;
    NevaServiceResult kicked = sys_service_call(
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    return kicked.status == NEVA_STATUS_OK ? 0 : -1;
}

uint8_t* tcpip_net_tx_acquire(uint32_t len, uint32_t* slot_out) {
    if (!g_net_ring || !slot_out || len == 0 || len > NEVA_PACKET_BYTES_MAX
        || g_net_ring->magic != NEVA_PACKET_RING_MAGIC) {
        return NULL;
    }
    uint32_t tx_cons = __atomic_load_n(&g_net_ring->tx_consumer, __ATOMIC_ACQUIRE);
    if (g_tx_producer - tx_cons >= NEVA_PACKET_RING_DEPTH) {
        (void)tcpip_net_flush_tx();
        tx_cons = __atomic_load_n(&g_net_ring->tx_consumer, __ATOMIC_ACQUIRE);
        if (g_tx_producer - tx_cons >= NEVA_PACKET_RING_DEPTH) {
            return NULL;
        }
    }
    uint32_t slot = g_tx_producer & (NEVA_PACKET_RING_DEPTH - 1U);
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
    g_tx_producer++;
    __atomic_store_n(&g_net_ring->tx_producer, g_tx_producer, __ATOMIC_RELEASE);
    g_tx_pending = 1;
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

int tcpip_net_rx_has_pending(void) {
    if (!g_net_ring) return 0;
    uint32_t prod = __atomic_load_n(&g_net_ring->rx_producer, __ATOMIC_ACQUIRE);
    uint32_t cons = __atomic_load_n(&g_net_ring->rx_consumer, __ATOMIC_ACQUIRE);
    return prod != cons;
}

int tcpip_net_rx_peek(const uint8_t** frame_out, uint32_t* len_out,
                      int* was_full_out) {
    if (!g_net_ring || !frame_out || !len_out) return -1;
    // Pure lock-free SHM poll: zero NET_DRIVER_RPC_KICK on empty RX (SILT-C15).
    uint32_t rx_prod = __atomic_load_n(&g_net_ring->rx_producer, __ATOMIC_ACQUIRE);
    if (was_full_out && (rx_prod - g_rx_consumer) >= NEVA_PACKET_RING_DEPTH) {
        *was_full_out = 1;
    }
    while (g_rx_consumer != rx_prod) {
        uint32_t slot = g_rx_consumer & (NEVA_PACKET_RING_DEPTH - 1U);
        NevaPacketDescriptorV1* descriptors =
            (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring))
            + NEVA_PACKET_RING_DEPTH;
        NevaPacketDescriptorV1 descriptor = descriptors[slot];
        if (descriptor.flags != NEVA_PACKET_FLAG_RX || descriptor.length == 0
            || descriptor.length > NEVA_PACKET_BYTES_MAX
            || descriptor.data_offset != neva_packet_rx_data_offset(slot)) {
            g_rx_consumer++;
            __atomic_store_n(&g_net_ring->rx_consumer, g_rx_consumer,
                             __ATOMIC_RELEASE);
            neva_log_warn("tcpipd: dropped malformed RX ring descriptor");
            continue;
        }
        *frame_out = (const uint8_t*)g_net_ring + descriptor.data_offset;
        *len_out = descriptor.length;
        return 1;
    }
    return 0;
}

void tcpip_net_rx_release(void) {
    if (!g_net_ring) return;
    g_rx_consumer++;
    __atomic_store_n(&g_net_ring->rx_consumer, g_rx_consumer, __ATOMIC_RELEASE);
}

int tcpip_net_recv(uint8_t* buf, uint32_t size) {
    if (!buf || size == 0) return -1;
    const uint8_t* frame = NULL;
    uint32_t len = 0;
    int rc = tcpip_net_rx_peek(&frame, &len, NULL);
    if (rc <= 0) return rc;
    if (len > size) {
        tcpip_net_rx_release();
        return 0;
    }
    memcpy(buf, frame, len);
    tcpip_net_rx_release();
    return (int)len;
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
    // Allow batched multi-packet signals (drv-virtio-net passes delivered=1..16)
    // without hitting event_state_prepare_signal NEVA_STATUS_OVERFLOW.
    int64_t event = sys_event_create(0, 65536ULL);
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
    g_tx_producer = 0;
    g_rx_consumer = 0;
    g_tx_pending = 0;
    return g_net_ring && g_net_ring != NEVA_MAP_FAILED
            && opened.status == NEVA_STATUS_OK
        ? 0 : -1;
}
