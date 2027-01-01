#include "tcpipd_internal.h"

#define SOCK_BUF_POOL_MAX 8U
#define TCP_MSS_MIN       536U

static int      g_tcp_hash[TCP_HASH_BUCKETS];
static int      g_tcp_ooo_free_head = -1;
static uint8_t* g_sock_buf_pool[SOCK_BUF_POOL_MAX];
static uint32_t g_sock_buf_pool_count = 0;

typedef NetTcpOptions TcpParsedOpts;

static inline uint16_t tcp_local_mss(const Socket* s) {
    return (s && s->peer_is_v6) ? (uint16_t)TCP_MSS_V6 : (uint16_t)TCP_MSS;
}

static inline uint32_t tcp_sock_mss(const Socket* s) {
    if (!s) return TCP_MSS;
    uint16_t local_mss = tcp_local_mss(s);
    if (s->peer_mss >= TCP_MSS_MIN && s->peer_mss <= local_mss) {
        return s->peer_mss;
    }
    return local_mss;
}

static inline uint16_t tcp_clamp_mss(uint16_t offered, uint16_t local_mss) {
    if (offered < TCP_MSS_MIN) return TCP_MSS_MIN;
    if (offered > local_mss) return local_mss;
    return offered;
}

static inline void tcp_clear_ack_pending(Socket* s) {
    if (!s) return;
    s->ack_pending = 0;
    s->ack_packets = 0;
    s->ack_deadline = 0;
    tcpip_mask_clear(g_ack_pending_mask, tcpip_socket_index(s));
}

void tcpip_tcp_init(void) {
    for (uint32_t i = 0; i < TCP_HASH_BUCKETS; i++) {
        g_tcp_hash[i] = -1;
    }
    for (int i = 0; i < MAX_TCP_OOO_SEGS; i++) {
        g_tcp_ooo_pool[i].used = 0;
        g_tcp_ooo_pool[i].next = (i + 1 < MAX_TCP_OOO_SEGS) ? (i + 1) : -1;
    }
    g_tcp_ooo_free_head = 0;
    tcpip_udp_pool_init();
    for (int i = 0; i < MAX_SOCKETS; i++) {
        g_sockets[i].hash_next = -1;
        g_sockets[i].parent_idx = -1;
        g_sockets[i].udp_head = -1;
        g_sockets[i].udp_tail = -1;
        g_sockets[i].ooo_head = -1;
    }
    tcpip_mask_clear_all(g_active_sock_mask);
    tcpip_mask_clear_all(g_ack_pending_mask);
    tcpip_mask_clear_all(g_tx_stalled_mask);
}

static uint32_t tcp_hash_bucket(uint16_t local_port, uint32_t remote_ip,
                                uint16_t remote_port) {
    uint32_t h = ((uint32_t)local_port * 2654435761U)
               ^ ((uint32_t)remote_port * 40503U)
               ^ remote_ip ^ (remote_ip >> 16);
    return h & (TCP_HASH_BUCKETS - 1U);
}

static uint32_t tcp_hash_bucket6(uint16_t local_port, const uint8_t remote_ip6[16],
                                 uint16_t remote_port) {
    uint32_t f = 0;
    for (int i = 0; i < 16; i += 4) {
        uint32_t w = ((uint32_t)remote_ip6[i] << 24)
                   | ((uint32_t)remote_ip6[i + 1] << 16)
                   | ((uint32_t)remote_ip6[i + 2] << 8)
                   | (uint32_t)remote_ip6[i + 3];
        f ^= w;
    }
    return tcp_hash_bucket(local_port, f, remote_port);
}

static uint32_t tcp_hash_bucket_sock(const Socket* s) {
    if (s->peer_is_v6) {
        return tcp_hash_bucket6(s->local_port, s->remote_ip6, s->remote_port);
    }
    return tcp_hash_bucket(s->local_port, s->remote_ip, s->remote_port);
}

void tcpip_tcp_hash_remove(Socket* s) {
    if (!s || !s->in_hash) return;
    int idx = tcpip_socket_index(s);
    uint32_t b = tcp_hash_bucket_sock(s);
    int prev = -1;
    int cur = g_tcp_hash[b];
    while (cur >= 0) {
        if (cur == idx) {
            if (prev < 0) g_tcp_hash[b] = s->hash_next;
            else g_sockets[prev].hash_next = s->hash_next;
            s->hash_next = -1;
            s->in_hash = 0;
            return;
        }
        prev = cur;
        cur = g_sockets[cur].hash_next;
    }
    // Defensive fallback in case tuple fields were modified before remove.
    for (uint32_t i = 0; i < TCP_HASH_BUCKETS; i++) {
        prev = -1;
        cur = g_tcp_hash[i];
        while (cur >= 0) {
            if (cur == idx) {
                if (prev < 0) g_tcp_hash[i] = s->hash_next;
                else g_sockets[prev].hash_next = s->hash_next;
                s->hash_next = -1;
                s->in_hash = 0;
                return;
            }
            prev = cur;
            cur = g_sockets[cur].hash_next;
        }
    }
    s->hash_next = -1;
    s->in_hash = 0;
}

void tcpip_tcp_hash_add(Socket* s) {
    if (!s) return;
    if (s->in_hash) tcpip_tcp_hash_remove(s);
    int idx = tcpip_socket_index(s);
    uint32_t b = tcp_hash_bucket_sock(s);
    s->hash_next = g_tcp_hash[b];
    g_tcp_hash[b] = idx;
    s->in_hash = 1;
}

uint32_t tcpip_generate_isn(uint32_t local_ip, uint16_t local_port,
                            uint32_t remote_ip, uint16_t remote_port) {
    uint8_t tuple[12];
    tuple[0] = (uint8_t)(local_ip >> 24);
    tuple[1] = (uint8_t)(local_ip >> 16);
    tuple[2] = (uint8_t)(local_ip >> 8);
    tuple[3] = (uint8_t)(local_ip);
    tuple[4] = (uint8_t)(remote_ip >> 24);
    tuple[5] = (uint8_t)(remote_ip >> 16);
    tuple[6] = (uint8_t)(remote_ip >> 8);
    tuple[7] = (uint8_t)(remote_ip);
    tuple[8] = (uint8_t)(local_port >> 8);
    tuple[9] = (uint8_t)(local_port);
    tuple[10] = (uint8_t)(remote_port >> 8);
    tuple[11] = (uint8_t)(remote_port);

    // RFC 6528: M (4us tick clock = 250 ticks/ms) + F(secret, 4-tuple).
    uint32_t clock_ticks = (uint32_t)(tcpip_uptime_ms() * 250ULL);
    uint64_t h = tcpip_siphash24((const uint8_t*)g_net_secret,
                                 tuple, sizeof(tuple));
    return clock_ticks + (uint32_t)(h ^ (h >> 32));
}

uint32_t tcpip_generate_isn6(const uint8_t local_ip6[16], uint16_t local_port,
                             const uint8_t remote_ip6[16], uint16_t remote_port) {
    uint8_t tuple[36];
    memcpy(tuple, local_ip6, 16);
    memcpy(tuple + 16, remote_ip6, 16);
    tuple[32] = (uint8_t)(local_port >> 8);
    tuple[33] = (uint8_t)(local_port);
    tuple[34] = (uint8_t)(remote_port >> 8);
    tuple[35] = (uint8_t)(remote_port);

    uint32_t clock_ticks = (uint32_t)(tcpip_uptime_ms() * 250ULL);
    uint64_t h = tcpip_siphash24((const uint8_t*)g_net_secret,
                                 tuple, sizeof(tuple));
    return clock_ticks + (uint32_t)(h ^ (h >> 32));
}

uint16_t tcpip_alloc_ephemeral_port(void) {
    for (uint32_t tries = 0; tries < 16384U; tries++) {
        uint16_t port = (uint16_t)g_next_port;
        g_next_port++;
        if (g_next_port > 65535U) g_next_port = 49152U;
        int used = 0;
        for (int word = 0; word < SOCK_MASK_WORDS && !used; word++) {
            uint64_t bits = g_active_sock_mask[word];
            while (bits) {
                int bit = __builtin_ctzll(bits);
                bits &= bits - 1ULL;
                const Socket* s = &g_sockets[(word << 6) + bit];
                if (s->active && s->local_port == port) {
                    used = 1;
                    break;
                }
            }
        }
        if (!used) return port;
    }
    return 49152U;
}

int tcpip_socket_index(const Socket* s) {
    return (int)(s - g_sockets);
}

// ============================================================================
// Recycled Socket Ring Buffer Slab Pool (SILT-H32, preserves VM_MAP_DONTFORK)
// ============================================================================

static uint8_t* sock_buf_alloc(void) {
    if (g_sock_buf_pool_count > 0) {
        return g_sock_buf_pool[--g_sock_buf_pool_count];
    }
    void* mem = sys_mmap(NULL, SOCK_BUF_CAP, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
                         0, 0);
    if (!mem || mem == NEVA_MAP_FAILED) return NULL;
    return (uint8_t*)mem;
}

static void sock_buf_release(uint8_t* buf) {
    if (!buf) return;
    if (g_sock_buf_pool_count < SOCK_BUF_POOL_MAX) {
        g_sock_buf_pool[g_sock_buf_pool_count++] = buf;
        return;
    }
    (void)sys_munmap(buf, SOCK_BUF_CAP);
}

int tcpip_ensure_send_buf(Socket* s) {
    if (!s) return -1;
    if (s->send_buf) return 0;
    uint8_t* mem = sock_buf_alloc();
    if (!mem) return -1;
    s->send_buf = mem;
    s->send_buf_head = 0;
    s->send_buf_len = 0;
    s->snd_nxt_off = 0;
    return 0;
}

int tcpip_ensure_recv_buf(Socket* s) {
    if (!s) return -1;
    if (s->recv_buf) return 0;
    uint8_t* mem = sock_buf_alloc();
    if (!mem) return -1;
    s->recv_buf = mem;
    s->recv_buf_head = 0;
    s->recv_buf_len = 0;
    return 0;
}

void tcpip_release_send_buf(Socket* s) {
    if (!s) return;
    if (s->send_buf) {
        sock_buf_release(s->send_buf);
        s->send_buf = NULL;
    }
    s->send_buf_head = 0;
    s->send_buf_len = 0;
    s->snd_nxt_off = 0;
}

void tcpip_release_recv_buf(Socket* s) {
    if (!s) return;
    if (s->recv_buf) {
        sock_buf_release(s->recv_buf);
        s->recv_buf = NULL;
    }
    s->recv_buf_head = 0;
    s->recv_buf_len = 0;
}

void tcpip_free_sock_bufs(Socket* s) {
    if (!s) return;
    tcpip_release_send_buf(s);
    tcpip_release_recv_buf(s);
}

void tcpip_free_udp_queue(Socket* s) {
    int cur = s->udp_head;
    while (cur >= 0) {
        int next = g_udp_pool[cur].next;
        tcpip_udp_slot_free(cur);
        cur = next;
    }
    s->udp_head = -1;
    s->udp_tail = -1;
    s->udp_count = 0;
}

static int tcp_ooo_slot_alloc(void) {
    if (g_tcp_ooo_free_head < 0) return -1;
    int idx = g_tcp_ooo_free_head;
    g_tcp_ooo_free_head = g_tcp_ooo_pool[idx].next;
    g_tcp_ooo_pool[idx].used = 1;
    g_tcp_ooo_pool[idx].next = -1;
    return idx;
}

static void tcp_ooo_slot_free(int idx) {
    if (idx < 0 || idx >= MAX_TCP_OOO_SEGS) return;
    g_tcp_ooo_pool[idx].used = 0;
    g_tcp_ooo_pool[idx].next = g_tcp_ooo_free_head;
    g_tcp_ooo_free_head = idx;
}

void tcpip_free_ooo_queue(Socket* s) {
    int cur = s->ooo_head;
    while (cur >= 0) {
        int next = g_tcp_ooo_pool[cur].next;
        tcp_ooo_slot_free(cur);
        cur = next;
    }
    s->ooo_head = -1;
    s->ooo_count = 0;
}

void tcpip_remove_from_parent_pending(Socket* child) {
    if (!child || child->parent_idx < 0 || child->parent_idx >= MAX_SOCKETS) {
        return;
    }
    Socket* parent = &g_sockets[child->parent_idx];
    int cidx = tcpip_socket_index(child);
    if (parent->active && parent->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < parent->pending_count; i++) {
            if (parent->pending[i] == cidx) {
                for (int j = i + 1; j < parent->pending_count; j++) {
                    parent->pending[j - 1] = parent->pending[j];
                }
                parent->pending_count--;
                break;
            }
        }
    }
    child->parent_idx = -1;
}

void tcpip_socket_init_tcp_cc(Socket* s) {
    uint16_t mss = tcp_local_mss(s);
    s->peer_mss = mss;
    s->wscale_enabled = 0;
    s->snd_wscale = 0;
    s->rcv_wscale = 0;
    s->sack_enabled = 0;
    s->snd_wnd = TCP_WINDOW;
    // RFC 6928 IW10 (SILT-C17).
    uint32_t iw = 10U * (uint32_t)mss;
    s->cwnd = iw < SOCK_BUF_CAP ? iw : SOCK_BUF_CAP;
    s->ssthresh = SOCK_BUF_CAP;
    s->in_recovery = 0;
    s->recover_seq = 0;
    s->bytes_acked = 0;
    s->has_small_in_flight = 0;
    s->snd_small_seq = 0;
    s->last_ipc_full_chunk = 0;
    s->tx_stalled = 0;
    s->srtt_ms8 = 0;
    s->rttvar_ms4 = 0;
    s->rto_ms = TCP_RTO_INIT_MS;
    s->rtt_valid = 0;
    s->rtt_measuring = 0;
    s->rtt_seq = 0;
    s->rtt_time = 0;
    s->dup_ack_count = 0;
    s->snd_nxt_off = 0;
    s->fin_pending = 0;
    s->ack_pending = 0;
    s->ack_packets = 0;
    s->ack_deadline = 0;
    s->linger_deadline = 0;
    s->persist_active = 0;
    s->persist_probe_sent = 0;
    s->persist_time = 0;
    s->persist_backoff_ms = 0;
    s->persist_probes = 0;
    s->sack_scoreboard_count = 0;
    s->sack_rexmit_seq = 0;
    tcpip_mask_clear(g_ack_pending_mask, tcpip_socket_index(s));
    tcpip_mask_clear(g_tx_stalled_mask, tcpip_socket_index(s));
}

void tcpip_tcp_sack_clear(Socket* s) {
    if (!s) return;
    s->sack_scoreboard_count = 0;
    s->sack_rexmit_seq = 0;
}

static void tcp_exit_persist(Socket* s) {
    if (!s) return;
    s->persist_active = 0;
    s->persist_probe_sent = 0;
    s->persist_time = 0;
    s->persist_backoff_ms = 0;
    s->persist_probes = 0;
}

static void tcp_enter_persist(Socket* s, uint64_t now) {
    if (!s) return;
    if (!s->persist_active) {
        s->persist_active = 1;
        s->persist_probe_sent = 0;
        uint32_t init_bo = s->rto_ms ? s->rto_ms : TCP_PERSIST_INIT_MS;
        if (init_bo < TCP_PERSIST_INIT_MS) init_bo = TCP_PERSIST_INIT_MS;
        if (init_bo > TCP_PERSIST_MAX_MS) init_bo = TCP_PERSIST_MAX_MS;
        s->persist_backoff_ms = init_bo;
        s->persist_probes = 0;
        s->persist_time = now + init_bo;
    }
    // Suspend RTO timer while peer advertises zero window so ZWP never trips TCP_MAX_RETRIES.
    s->retransmit_time = 0;
}

void tcpip_socket_teardown(Socket* s) {
    if (!s) return;
    int idx = tcpip_socket_index(s);
    uint32_t old_owner_tgid = s->owner_tgid;
    tcpip_tcp_hash_remove(s);
    tcpip_remove_from_parent_pending(s);
    tcpip_free_ooo_queue(s);
    tcpip_free_udp_queue(s);
    tcpip_free_sock_bufs(s);
    tcpip_close_socket_event(s);
    tcpip_mask_clear(g_active_sock_mask, idx);
    tcpip_mask_clear(g_ack_pending_mask, idx);
    tcpip_mask_clear(g_tx_stalled_mask, idx);
    s->tcp_state = TCP_CLOSED;
    s->refcount = 0;
    s->active = 0;
    s->tx_stalled = 0;
    s->ack_pending = 0;
    s->ack_packets = 0;
    s->ack_deadline = 0;
    s->retransmit_time = 0;
    s->syn_rcvd_deadline = 0;
    s->linger_deadline = 0;
    tcp_exit_persist(s);
    tcpip_tcp_sack_clear(s);
    s->last_auth_tid = 0;
    s->last_auth_ms = 0;
    if (old_owner_tgid != 0) {
        tcpip_reap_pid_event_if_unused(old_owner_tgid);
    }
}

static void tcp_rtt_update(Socket* s, uint32_t r_ms) {
    if (r_ms == 0) r_ms = 1U;
    if (r_ms > TCP_RTO_MAX_MS) r_ms = TCP_RTO_MAX_MS;
    if (!s->rtt_valid) {
        s->srtt_ms8 = r_ms << 3;
        s->rttvar_ms4 = r_ms << 1; // 4 * (R / 2) = 2 * R
        s->rtt_valid = 1;
    } else {
        uint32_t srtt = s->srtt_ms8 >> 3;
        uint32_t diff = srtt > r_ms ? (srtt - r_ms) : (r_ms - srtt);
        s->rttvar_ms4 = s->rttvar_ms4 - (s->rttvar_ms4 >> 2) + diff;
        s->srtt_ms8 = s->srtt_ms8 - (s->srtt_ms8 >> 3) + r_ms;
    }
    uint32_t k_rttvar = s->rttvar_ms4;
    if (k_rttvar < 50U) k_rttvar = 50U;
    uint32_t rto = (s->srtt_ms8 >> 3) + k_rttvar;
    if (rto < TCP_RTO_MIN_MS) rto = TCP_RTO_MIN_MS;
    if (rto > TCP_RTO_MAX_MS) rto = TCP_RTO_MAX_MS;
    s->rto_ms = rto;
}

// ============================================================================
// Sorted TCP OOO Reassembly & RFC 2018 SACK Block Builder
// ============================================================================

static void tcp_ooo_store(Socket* s, uint32_t seq, const uint8_t* data, uint16_t len) {
    if (!data || len == 0 || len > TCP_OOO_DATA_MAX) return;
    int prev = -1;
    int cur = s->ooo_head;
    while (cur >= 0) {
        int32_t cmp = (int32_t)(seq - g_tcp_ooo_pool[cur].seq);
        if (cmp == 0) {
            if (len > g_tcp_ooo_pool[cur].len) {
                memcpy(g_tcp_ooo_pool[cur].data, data, len);
                g_tcp_ooo_pool[cur].len = len;
            }
            return;
        }
        if (cmp < 0) break;
        prev = cur;
        cur = g_tcp_ooo_pool[cur].next;
    }
    // Enforce per-socket OOO cap so one connection cannot starve the global pool (SN-NET-07).
    if (s->ooo_count >= MAX_TCP_OOO_PER_SOCKET) return;

    int slot = tcp_ooo_slot_alloc();
    if (slot < 0) return;
    g_tcp_ooo_pool[slot].seq = seq;
    g_tcp_ooo_pool[slot].len = len;
    memcpy(g_tcp_ooo_pool[slot].data, data, len);
    g_tcp_ooo_pool[slot].next = cur;
    if (prev < 0) s->ooo_head = slot;
    else g_tcp_ooo_pool[prev].next = slot;
    s->ooo_count++;
}

static uint32_t tcp_ooo_drain(Socket* s) {
    uint32_t drained = 0;
    if (!s->recv_buf && s->ooo_head >= 0 && tcpip_ensure_recv_buf(s) < 0) {
        return 0;
    }
    // List is maintained in ascending seq order: single O(K) pass drains all contiguous segments.
    while (s->ooo_head >= 0) {
        int cur = s->ooo_head;
        TcpOooSlot* node = &g_tcp_ooo_pool[cur];
        int32_t rel = (int32_t)(node->seq - s->ack_num);
        if (rel > 0) break;

        uint32_t trim = (uint32_t)(s->ack_num - node->seq);
        if (trim >= node->len) {
            s->ooo_head = node->next;
            tcp_ooo_slot_free(cur);
            if (s->ooo_count > 0) s->ooo_count--;
            continue;
        }
        uint32_t rem_len = node->len - trim;
        uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
        uint32_t copy = rem_len <= space ? rem_len : space;
        if (copy == 0) break;
        tcpip_ring_write(s->recv_buf, s->recv_buf_head, s->recv_buf_len,
                         node->data + trim, copy);
        s->recv_buf_len += copy;
        s->ack_num += copy;
        drained += copy;
        if (copy == rem_len) {
            s->ooo_head = node->next;
            tcp_ooo_slot_free(cur);
            if (s->ooo_count > 0) s->ooo_count--;
            continue;
        }
        break;
    }
    return drained;
}

static int tcp_build_sack_blocks(const Socket* s, uint32_t left[3], uint32_t right[3]) {
    if (!s || !s->sack_enabled || s->ooo_head < 0) return 0;
    int count = 0;
    int cur = s->ooo_head;
    while (cur >= 0) {
        const TcpOooSlot* node = &g_tcp_ooo_pool[cur];
        uint32_t l = node->seq;
        uint32_t r = node->seq + node->len;
        if (count > 0 && (int32_t)(l - right[count - 1]) <= 0) {
            if ((int32_t)(r - right[count - 1]) > 0) {
                right[count - 1] = r;
            }
        } else {
            if (count >= 3) break;
            left[count] = l;
            right[count] = r;
            count++;
        }
        cur = node->next;
    }
    return count;
}

static void tcp_parse_options(const uint8_t* opt, uint32_t opt_len,
                              TcpParsedOpts* out) {
    net_tcp_parse_options(opt, (size_t)opt_len, out);
}

static void tcp_sack_trim_una(Socket* s) {
    if (!s) return;
    uint8_t out_n = 0;
    uint32_t una = s->send_una_seq;
    for (uint8_t i = 0; i < s->sack_scoreboard_count; i++) {
        uint32_t l = s->sack_scoreboard[i].left;
        uint32_t r = s->sack_scoreboard[i].right;
        if ((int32_t)(r - una) <= 0) continue;
        if ((int32_t)(l - una) < 0) l = una;
        if ((int32_t)(r - l) <= 0) continue;
        s->sack_scoreboard[out_n].left = l;
        s->sack_scoreboard[out_n].right = r;
        out_n++;
    }
    s->sack_scoreboard_count = out_n;
    if (s->in_recovery && (int32_t)(s->sack_rexmit_seq - una) < 0) {
        s->sack_rexmit_seq = una;
    }
}

static void tcp_sack_record_blocks(Socket* s, const NetTcpSackBlock* blocks,
                                   uint8_t count) {
    if (!s || !s->sack_enabled || !blocks || count == 0U || s->snd_nxt_off == 0U) {
        return;
    }
    uint32_t una = s->send_una_seq;
    uint32_t nxt = una + s->snd_nxt_off;
    for (uint8_t b = 0; b < count; b++) {
        uint32_t l = blocks[b].left;
        uint32_t r = blocks[b].right;
        if ((int32_t)(r - una) <= 0 || (int32_t)(l - nxt) >= 0) continue;
        if ((int32_t)(l - una) < 0) l = una;
        if ((int32_t)(r - nxt) > 0) r = nxt;
        if ((int32_t)(r - l) <= 0) continue;

        // Merge [l, r) into the sorted non-overlapping scoreboard.
        NetTcpSackBlock merged[TCP_SCOREBOARD_MAX + 1U];
        uint8_t mcount = 0;
        int inserted = 0;
        for (uint8_t i = 0; i < s->sack_scoreboard_count; i++) {
            uint32_t cl = s->sack_scoreboard[i].left;
            uint32_t cr = s->sack_scoreboard[i].right;
            if ((int32_t)(cr - l) < 0) {
                merged[mcount++] = s->sack_scoreboard[i];
            } else if ((int32_t)(r - cl) < 0) {
                if (!inserted) {
                    merged[mcount++] = (NetTcpSackBlock){ l, r };
                    inserted = 1;
                }
                merged[mcount++] = s->sack_scoreboard[i];
            } else {
                if ((int32_t)(cl - l) < 0) l = cl;
                if ((int32_t)(cr - r) > 0) r = cr;
            }
        }
        if (!inserted) {
            merged[mcount++] = (NetTcpSackBlock){ l, r };
        }
        if (mcount > TCP_SCOREBOARD_MAX) {
            // Keep the highest-sequence blocks (or lowest closest to una).
            mcount = TCP_SCOREBOARD_MAX;
        }
        for (uint8_t i = 0; i < mcount; i++) {
            s->sack_scoreboard[i] = merged[i];
        }
        s->sack_scoreboard_count = mcount;
    }
}

static uint32_t tcp_sack_sacked_bytes(const Socket* s) {
    if (!s || s->sack_scoreboard_count == 0U) return 0U;
    uint32_t total = 0U;
    for (uint8_t i = 0; i < s->sack_scoreboard_count; i++) {
        int32_t span = (int32_t)(s->sack_scoreboard[i].right
                                 - s->sack_scoreboard[i].left);
        if (span > 0) total += (uint32_t)span;
    }
    return total > s->snd_nxt_off ? s->snd_nxt_off : total;
}

static Socket* tcp_find_socket(uint32_t dst_ip, uint16_t local_port,
                               uint32_t remote_ip, uint16_t remote_port) {
    // O(1) hash lookup for connected/half-open IPv4 TCP 4-tuples (PERF-NET-06).
    uint32_t b = tcp_hash_bucket(local_port, remote_ip, remote_port);
    int cur = g_tcp_hash[b];
    while (cur >= 0) {
        Socket* s = &g_sockets[cur];
        if (s->active && s->type == SOCK_STREAM && !s->peer_is_v6
            && s->tcp_state != TCP_LISTEN
            && s->local_port == local_port
            && s->remote_ip == remote_ip
            && s->remote_port == remote_port) {
            return s;
        }
        cur = s->hash_next;
    }
    Socket* dual_fallback = NULL;
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_STREAM
                || s->tcp_state != TCP_LISTEN
                || s->local_port != local_port) {
                continue;
            }
            if (s->family != TCPIP_AF_INET6) {
                if (s->local_ip == dst_ip) return s;
                if (s->local_ip == 0 && !dual_fallback) dual_fallback = s;
            } else if (!s->v6only) {
                uint32_t mapped = 0;
                if (net_ipv6_is_v4mapped(s->local_ip6, &mapped) && mapped == dst_ip) {
                    return s;
                }
                if (net_ipv6_is_unspec(s->local_ip6) && !dual_fallback) {
                    dual_fallback = s;
                }
            }
        }
    }
    return dual_fallback;
}

static Socket* tcp_find_socket6(const uint8_t dst_ip6[16], uint16_t local_port,
                                const uint8_t remote_ip6[16], uint16_t remote_port) {
    uint32_t b = tcp_hash_bucket6(local_port, remote_ip6, remote_port);
    int cur = g_tcp_hash[b];
    while (cur >= 0) {
        Socket* s = &g_sockets[cur];
        if (s->active && s->type == SOCK_STREAM && s->peer_is_v6
            && s->tcp_state != TCP_LISTEN
            && s->local_port == local_port
            && s->remote_port == remote_port
            && memcmp(s->remote_ip6, remote_ip6, 16) == 0) {
            return s;
        }
        cur = s->hash_next;
    }
    Socket* wild_fallback = NULL;
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = g_active_sock_mask[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_STREAM || s->family != TCPIP_AF_INET6
                || s->tcp_state != TCP_LISTEN || s->local_port != local_port) {
                continue;
            }
            if (memcmp(s->local_ip6, dst_ip6, 16) == 0) return s;
            if (net_ipv6_is_unspec(s->local_ip6) && !wild_fallback) {
                wild_fallback = s;
            }
        }
    }
    return wild_fallback;
}

static uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip,
                             const uint8_t* tcp_hdr, uint32_t tcp_len) {
    uint8_t pseudo[12];
    uint32_t sip = htonl(src_ip);
    uint32_t dip = htonl(dst_ip);
    memcpy(pseudo + 0, &sip, 4);
    memcpy(pseudo + 4, &dip, 4);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    pseudo[10] = (uint8_t)((tcp_len >> 8) & 0xFFU);
    pseudo[11] = (uint8_t)(tcp_len & 0xFFU);
    uint64_t acc = net_csum_accum_raw(pseudo, 12)
                 + net_csum_accum_raw(tcp_hdr, tcp_len);
    return net_csum_fold(acc);
}

uint16_t tcpip_socket_window(const Socket* s) {
    if (!s || s->recv_buf_len >= SOCK_BUF_CAP) return 0U;
    uint32_t avail = SOCK_BUF_CAP - s->recv_buf_len;
    if (s->wscale_enabled && s->rcv_wscale > 0) {
        uint32_t scaled = avail >> s->rcv_wscale;
        return scaled > 65535U ? 65535U : (uint16_t)scaled;
    }
    return avail > TCP_WINDOW ? (uint16_t)TCP_WINDOW : (uint16_t)avail;
}

static inline int tcp_seq_in_window(uint32_t seq, uint32_t rcv_nxt,
                                    uint32_t rcv_wnd) {
    if (rcv_wnd == 0) return seq == rcv_nxt;
    return (uint32_t)(seq - rcv_nxt) < rcv_wnd;
}

// ============================================================================
// Direct-to-Ring Segment Builders (Zero Stack Copy + Loopback Csum Bypass)
// ============================================================================

static uint32_t tcp_write_syn_options(uint8_t* opt, uint16_t mss,
                                      int include_sack, int include_wscale,
                                      uint8_t rcv_wscale) {
    uint32_t pos = 0;
    // MSS (4 bytes)
    opt[pos++] = 2U;
    opt[pos++] = 4U;
    opt[pos++] = (uint8_t)(mss >> 8);
    opt[pos++] = (uint8_t)(mss & 0xFFU);
    if (include_sack) {
        // NOP, NOP, SACK-Permitted (4 bytes)
        opt[pos++] = 1U;
        opt[pos++] = 1U;
        opt[pos++] = 4U;
        opt[pos++] = 2U;
    }
    if (include_wscale) {
        // NOP, Window Scale (4 bytes)
        opt[pos++] = 1U;
        opt[pos++] = 3U;
        opt[pos++] = 3U;
        opt[pos++] = rcv_wscale;
    }
    return pos;
}

static uint32_t tcp_write_sack_options(uint8_t* opt, const uint32_t left[3],
                                       const uint32_t right[3], int nblocks) {
    if (nblocks <= 0) return 0;
    uint32_t pos = 0;
    opt[pos++] = 1U;
    opt[pos++] = 1U;
    opt[pos++] = 5U;
    opt[pos++] = (uint8_t)(2U + (uint32_t)nblocks * 8U);
    for (int i = 0; i < nblocks; i++) {
        uint32_t l = htonl(left[i]);
        uint32_t r = htonl(right[i]);
        memcpy(opt + pos, &l, 4);
        pos += 4U;
        memcpy(opt + pos, &r, 4);
        pos += 4U;
    }
    return pos;
}

static int tcp_send_segment_v4_ex(uint32_t src_ip, uint32_t dst_ip,
                                  uint16_t src_port, uint16_t dst_port,
                                  uint32_t seq, uint32_t ack, uint8_t flags,
                                  const uint8_t* opt, uint32_t opt_len,
                                  const uint8_t* data, uint16_t data_len,
                                  uint16_t window) {
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader) + opt_len;
    uint32_t total = hdr_len + data_len;
    uint32_t eff_src = src_ip ? src_ip : (is_loopback_ip(dst_ip) ? dst_ip : g_ip);
    TcpipTxBuf tx;
    if (tcpip_ipv4_tx_begin(eff_src, dst_ip, IP_PROTO_TCP, total, 0, &tx) < 0) {
        return -1;
    }
    TcpHeader* tcp = (TcpHeader*)tx.payload;
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons(window);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (opt_len > 0 && opt) {
        memcpy(tx.payload + sizeof(TcpHeader), opt, opt_len);
    }
    if (data && data_len > 0) {
        memcpy(tx.payload + hdr_len, data, data_len);
    }
    if (!tx.is_loopback) {
        tcp->checksum = htons(tcp_checksum(eff_src, dst_ip, tx.payload, total));
    }
    return tcpip_ipv4_tx_commit(&tx);
}

static int tcp_send_segment_v6_ex(const uint8_t src_ip6[16],
                                  const uint8_t dst_ip6[16],
                                  uint16_t src_port, uint16_t dst_port,
                                  uint32_t seq, uint32_t ack, uint8_t flags,
                                  const uint8_t* opt, uint32_t opt_len,
                                  const uint8_t* data, uint16_t data_len,
                                  uint16_t window) {
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader) + opt_len;
    uint32_t total = hdr_len + data_len;
    uint8_t eff_src[16];
    if (src_ip6 && !net_ipv6_is_unspec(src_ip6)) {
        memcpy(eff_src, src_ip6, 16);
    } else {
        tcpip_ipv6_select_src(dst_ip6, eff_src);
    }
    TcpipTxBuf tx;
    if (tcpip_ipv6_tx_begin(eff_src, dst_ip6, IP_PROTO_TCP, 64, total, 0, &tx) < 0) {
        return -1;
    }
    TcpHeader* tcp = (TcpHeader*)tx.payload;
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons(window);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (opt_len > 0 && opt) {
        memcpy(tx.payload + sizeof(TcpHeader), opt, opt_len);
    }
    if (data && data_len > 0) {
        memcpy(tx.payload + hdr_len, data, data_len);
    }
    if (!tx.is_loopback) {
        tcp->checksum = htons(net_ipv6_upper_checksum(eff_src, dst_ip6,
                                                      IP_PROTO_TCP,
                                                      tx.payload, total));
    }
    return tcpip_ipv6_tx_commit(&tx);
}

void tcpip_tcp_send_segment_win(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                                uint16_t dst_port, uint32_t seq, uint32_t ack,
                                uint8_t flags, const uint8_t* data,
                                uint16_t data_len, uint16_t window) {
    uint8_t opt[12];
    uint32_t opt_len = 0;
    if ((flags & TCP_SYN) != 0 && data_len == 0) {
        int is_active_syn = ((flags & TCP_ACK) == 0);
        opt_len = tcp_write_syn_options(opt, TCP_MSS, is_active_syn, is_active_syn, 0);
    }
    (void)tcp_send_segment_v4_ex(src_ip, dst_ip, src_port, dst_port, seq, ack,
                                 flags, opt_len > 0 ? opt : NULL, opt_len,
                                 data, data_len, window);
}

static int tcp_send_sock_segment_rc(const Socket* s, uint32_t seq, uint32_t ack,
                                    uint8_t flags, const uint8_t* data,
                                    uint16_t data_len, uint16_t window) {
    if (!s) return -1;
    uint8_t opt[32];
    uint32_t opt_len = 0;
    if ((flags & TCP_SYN) != 0 && data_len == 0) {
        int is_active_syn = ((flags & TCP_ACK) == 0);
        int want_sack = is_active_syn ? 1 : (int)s->sack_enabled;
        int want_wscale = is_active_syn ? 1 : (int)s->wscale_enabled;
        opt_len = tcp_write_syn_options(opt, tcp_local_mss(s),
                                        want_sack, want_wscale, s->rcv_wscale);
    } else if (flags == TCP_ACK && data_len == 0
               && s->sack_enabled && s->ooo_head >= 0) {
        uint32_t sl[3], sr[3];
        int nb = tcp_build_sack_blocks(s, sl, sr);
        opt_len = tcp_write_sack_options(opt, sl, sr, nb);
    }
    const uint8_t* opt_ptr = opt_len > 0 ? opt : NULL;
    if (s->peer_is_v6) {
        return tcp_send_segment_v6_ex(s->local_ip6, s->remote_ip6,
                                      s->local_port, s->remote_port,
                                      seq, ack, flags, opt_ptr, opt_len,
                                      data, data_len, window);
    }
    return tcp_send_segment_v4_ex(s->local_ip, s->remote_ip,
                                  s->local_port, s->remote_port,
                                  seq, ack, flags, opt_ptr, opt_len,
                                  data, data_len, window);
}

void tcpip_tcp_send_sock_segment_win(const Socket* s, uint32_t seq, uint32_t ack,
                                     uint8_t flags, const uint8_t* data,
                                     uint16_t data_len, uint16_t window) {
    (void)tcp_send_sock_segment_rc(s, seq, ack, flags, data, data_len, window);
}

void tcpip_tcp_send_sock_ack(Socket* s) {
    if (!s) return;
    tcp_clear_ack_pending(s);
    (void)tcp_send_sock_segment_rc(s, s->seq_num, s->ack_num, TCP_ACK,
                                   NULL, 0, tcpip_socket_window(s));
}

void tcpip_tcp_send_sock_rst(const Socket* s, uint32_t seq) {
    if (!s) return;
    (void)tcp_send_sock_segment_rc(s, seq, 0, TCP_RST, NULL, 0, (uint16_t)TCP_WINDOW);
}

static int tcp_send_ring_segment(Socket* s, uint32_t off, uint16_t seg_len,
                                 uint8_t flags) {
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader);
    uint32_t total = hdr_len + seg_len;
    if (!s || !s->send_buf) return -1;

    TcpipTxBuf tx;
    uint8_t eff_src6[16];
    uint32_t eff_src4 = 0;

    if (s->peer_is_v6) {
        if (!net_ipv6_is_unspec(s->local_ip6)) {
            memcpy(eff_src6, s->local_ip6, 16);
        } else {
            tcpip_ipv6_select_src(s->remote_ip6, eff_src6);
        }
        if (tcpip_ipv6_tx_begin(eff_src6, s->remote_ip6, IP_PROTO_TCP, 64,
                                total, 1, &tx) < 0) {
            return -1;
        }
    } else {
        eff_src4 = s->local_ip
            ? s->local_ip : (is_loopback_ip(s->remote_ip) ? s->remote_ip : g_ip);
        if (tcpip_ipv4_tx_begin(eff_src4, s->remote_ip, IP_PROTO_TCP,
                                total, 1, &tx) < 0) {
            return -1;
        }
    }

    // Write TCP header + ring payload directly into TX ring / loopback slot (SILT-C15).
    TcpHeader* tcp = (TcpHeader*)tx.payload;
    tcp->src_port = htons(s->local_port);
    tcp->dst_port = htons(s->remote_port);
    tcp->seq_num = htonl(s->send_una_seq + off);
    tcp->ack_num = htonl(s->ack_num);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons(tcpip_socket_window(s));
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (seg_len > 0) {
        tcpip_ring_read_at(s->send_buf, s->send_buf_head, off,
                           tx.payload + hdr_len, seg_len);
    }

    // Skip redundant checksum on trusted in-daemon loopback (SILT-H29).
    if (!tx.is_loopback) {
        if (s->peer_is_v6) {
            tcp->checksum = htons(net_ipv6_upper_checksum(eff_src6, s->remote_ip6,
                                                          IP_PROTO_TCP,
                                                          tx.payload, total));
        } else {
            tcp->checksum = htons(tcp_checksum(eff_src4, s->remote_ip,
                                               tx.payload, total));
        }
    }

    int rc = s->peer_is_v6 ? tcpip_ipv6_tx_commit(&tx) : tcpip_ipv4_tx_commit(&tx);
    if (rc == 0 && (flags & TCP_ACK) != 0) {
        // Piggybacked ACK satisfies any pending delayed ACK.
        tcp_clear_ack_pending(s);
    }
    return rc;
}

void tcpip_tcp_send_segment(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                            uint16_t dst_port, uint32_t seq, uint32_t ack,
                            uint8_t flags, const uint8_t* data,
                            uint16_t data_len) {
    tcpip_tcp_send_segment_win(src_ip, dst_ip, src_port, dst_port, seq, ack,
                               flags, data, data_len, (uint16_t)TCP_WINDOW);
}

void tcpip_tcp_send_rst(uint32_t src_ip, uint32_t dst_ip,
                        uint16_t src_port, uint16_t dst_port, uint32_t seq) {
    tcpip_tcp_send_segment(src_ip, dst_ip, src_port, dst_port, seq, 0, TCP_RST, NULL, 0);
}

void tcpip_tcp_send_rst_ack(uint32_t src_ip, uint32_t dst_ip,
                            uint16_t src_port, uint16_t dst_port,
                            uint32_t seq, uint32_t ack) {
    tcpip_tcp_send_segment(src_ip, dst_ip, src_port, dst_port,
                           seq, ack, TCP_RST | TCP_ACK, NULL, 0);
}

// ============================================================================
// Backpressure-Aware TCP Transmission (SILT-H28 + SILT-C17)
// ============================================================================

void tcpip_tcp_transmit_ex(Socket* s, int allow_tail_flush) {
    if (!s || !s->active || s->type != SOCK_STREAM) return;
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT
        && s->tcp_state != TCP_FIN_WAIT_1 && s->tcp_state != TCP_CLOSING
        && s->tcp_state != TCP_LAST_ACK) {
        return;
    }

    int idx = tcpip_socket_index(s);
    uint64_t now = tcpip_uptime_ms();
    uint32_t eff_wnd = s->snd_wnd < s->cwnd ? s->snd_wnd : s->cwnd;
    uint32_t mss = tcp_sock_mss(s);
    int stalled = 0;

    if (s->snd_wnd > 0 && s->persist_active) {
        tcp_exit_persist(s);
    }

    while (s->send_buf && s->snd_nxt_off < s->send_buf_len
           && s->snd_nxt_off < eff_wnd) {
        uint32_t avail_data = s->send_buf_len - s->snd_nxt_off;
        uint32_t avail_wnd = eff_wnd - s->snd_nxt_off;
        uint32_t seg = avail_data < avail_wnd ? avail_data : avail_wnd;
        if (seg > mss) seg = mss;

        // Minshall-modified Nagle + multi-chunk IPC flush (SILT-C17):
        // never stall mid-write or on 4,000 B IPC chunks; only coalesce genuine
        // small interactive writes while a prior small segment is still unacked.
        if (!s->nodelay && !s->fin_pending && !s->shut_wr && !allow_tail_flush
            && seg < mss && s->snd_nxt_off > 0 && s->has_small_in_flight
            && (s->snd_nxt_off + seg == s->send_buf_len)) {
            break;
        }

        uint8_t flags = TCP_ACK;
        if (s->snd_nxt_off + seg == s->send_buf_len) flags |= TCP_PSH;

        // SILT-H28: verify TX ring / loopback queue accepted the segment BEFORE
        // advancing snd_nxt_off, seq_num, or RTT state!
        if (tcp_send_ring_segment(s, s->snd_nxt_off, (uint16_t)seg, flags) < 0) {
            stalled = 1;
            break;
        }

        if (!s->rtt_measuring && s->retransmit_count == 0) {
            s->rtt_measuring = 1;
            s->rtt_seq = s->send_una_seq + s->snd_nxt_off;
            s->rtt_time = now;
        }
        if (seg < mss) {
            s->has_small_in_flight = 1;
            s->snd_small_seq = s->send_una_seq + s->snd_nxt_off + seg;
        }
        s->snd_nxt_off += seg;
        s->seq_num = s->send_una_seq + s->snd_nxt_off;
    }

    if (!stalled && s->fin_pending && s->snd_nxt_off == s->send_buf_len) {
        if (tcp_send_sock_segment_rc(s, s->seq_num, s->ack_num,
                                     TCP_FIN | TCP_ACK, NULL, 0,
                                     tcpip_socket_window(s)) == 0) {
            tcp_clear_ack_pending(s);
            s->seq_num++;
            s->fin_pending = 0;
            if (s->retransmit_time == 0) {
                s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
            }
        } else {
            stalled = 1;
        }
    }

    if (stalled) {
        s->tx_stalled = 1;
        tcpip_mask_set(g_tx_stalled_mask, idx);
    } else if (s->tx_stalled) {
        s->tx_stalled = 0;
        tcpip_mask_clear(g_tx_stalled_mask, idx);
    }

    if (s->send_buf_len > 0 && s->snd_wnd == 0 && s->snd_nxt_off == 0) {
        // Enter zero-window persist mode instead of arming RTO.
        tcp_enter_persist(s, now);
    } else if (s->send_buf_len > 0 && s->retransmit_time == 0) {
        s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
    }
}

void tcpip_tcp_transmit(Socket* s) {
    tcpip_tcp_transmit_ex(s, 0);
}

int tcpip_tcp_resume_stalled(void) {
    if (!tcpip_mask_any(g_tx_stalled_mask)) return 0;

    uint64_t words[SOCK_MASK_WORDS];
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        words[word] = g_tx_stalled_mask[word];
        g_tx_stalled_mask[word] = 0ULL;
    }
    int progress = 0;
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = words[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_STREAM) continue;
            s->tx_stalled = 0;
            uint32_t old_off = s->snd_nxt_off;
            uint8_t old_fin = s->fin_pending;
            tcpip_tcp_transmit_ex(s, 1);
            if (s->snd_nxt_off != old_off || s->fin_pending != old_fin) {
                progress = 1;
            }
        }
    }
    return progress;
}

void tcpip_tcp_send_zwp(Socket* s) {
    if (!s || !s->active || s->type != SOCK_STREAM
        || !s->send_buf || s->send_buf_len == 0) {
        return;
    }
    // RFC 9293 §3.8.6.1: probe with 1 byte at SND.UNA without mutating
    // snd_nxt_off, retransmit_count, cwnd, or RTO state.
    if (tcp_send_ring_segment(s, 0, 1U, TCP_ACK) == 0) {
        s->persist_probe_sent = 1;
    } else {
        s->tx_stalled = 1;
        tcpip_mask_set(g_tx_stalled_mask, tcpip_socket_index(s));
    }
}

static int tcp_sack_retransmit_next(Socket* s) {
    if (!s || !s->active || !s->send_buf || s->send_buf_len == 0
        || !s->sack_enabled || s->sack_scoreboard_count == 0U) {
        return 0;
    }
    uint32_t una = s->send_una_seq;
    uint32_t cursor = s->sack_rexmit_seq;
    if ((int32_t)(cursor - una) < 0) cursor = una;
    uint32_t high_sacked = s->sack_scoreboard[s->sack_scoreboard_count - 1U].right;
    uint32_t mss = tcp_sock_mss(s);

    for (uint8_t i = 0; i < s->sack_scoreboard_count; i++) {
        uint32_t l = s->sack_scoreboard[i].left;
        uint32_t r = s->sack_scoreboard[i].right;
        if ((int32_t)(r - cursor) <= 0) continue;
        if ((int32_t)(l - cursor) > 0) {
            uint32_t off = cursor - una;
            if (off >= s->send_buf_len) return 0;
            uint32_t hole = l - cursor;
            uint32_t rem = s->send_buf_len - off;
            uint32_t seg = hole < rem ? hole : rem;
            if (seg > mss) seg = mss;
            if (seg == 0U) return 0;
            if (tcp_send_ring_segment(s, off, (uint16_t)seg,
                                      TCP_ACK | TCP_PSH) == 0) {
                s->sack_rexmit_seq = cursor + seg;
                return 1;
            }
            s->tx_stalled = 1;
            tcpip_mask_set(g_tx_stalled_mask, tcpip_socket_index(s));
            return -1;
        }
        cursor = r;
        if ((int32_t)(cursor - high_sacked) >= 0) break;
    }
    return 0;
}

void tcpip_tcp_retransmit_una(Socket* s) {
    if (!s || !s->active || s->type != SOCK_STREAM) return;
    if (s->send_buf && s->send_buf_len > 0) {
        if (s->snd_wnd == 0 && s->snd_nxt_off == 0) {
            tcpip_tcp_send_zwp(s);
            return;
        }
        uint32_t seg = s->send_buf_len;
        int advance_nxt = 0;
        uint32_t mss = tcp_sock_mss(s);
        if (s->snd_nxt_off > 0 && seg > s->snd_nxt_off) seg = s->snd_nxt_off;
        if (seg > mss) seg = mss;
        if (s->snd_nxt_off == 0) {
            advance_nxt = 1;
        }
        if (tcp_send_ring_segment(s, 0, (uint16_t)seg, TCP_ACK | TCP_PSH) == 0) {
            if (advance_nxt) {
                s->snd_nxt_off = seg;
                s->seq_num = s->send_una_seq + seg;
            }
        } else {
            s->tx_stalled = 1;
            tcpip_mask_set(g_tx_stalled_mask, tcpip_socket_index(s));
        }
    } else if ((s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_CLOSING
                || s->tcp_state == TCP_LAST_ACK)
               && !s->fin_pending) {
        (void)tcp_send_sock_segment_rc(s, s->seq_num - 1U, s->ack_num,
                                       TCP_FIN | TCP_ACK, NULL, 0,
                                       tcpip_socket_window(s));
    }
}

uint32_t tcpip_socket_ready_mask(const Socket* s) {
    if (!s || !s->active) return TCPIP_READY_ERR;
    uint32_t mask = 0;
    if (s->type == SOCK_DGRAM) {
        if (s->udp_count > 0) mask |= TCPIP_READY_READ;
        mask |= TCPIP_READY_WRITE;
        return mask;
    }
    if (s->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < s->pending_count; i++) {
            int cidx = s->pending[i];
            if (cidx >= 0 && cidx < MAX_SOCKETS && g_sockets[cidx].active
                && g_sockets[cidx].tcp_state != TCP_SYN_RECEIVED) {
                mask |= TCPIP_READY_READ;
                break;
            }
        }
        return mask;
    }
    if (s->recv_buf_len > 0 || s->shut_rd
        || s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_LAST_ACK
        || s->tcp_state == TCP_TIME_WAIT || s->tcp_state == TCP_CLOSED) {
        mask |= TCPIP_READY_READ;
    }
    if (!s->shut_wr
        && (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)
        && s->send_buf_len < SOCK_BUF_CAP) {
        mask |= TCPIP_READY_WRITE;
    }
    if (s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_LAST_ACK
        || s->tcp_state == TCP_TIME_WAIT || s->tcp_state == TCP_CLOSED) {
        mask |= TCPIP_READY_HUP;
    }
    if (s->last_error != 0) mask |= TCPIP_READY_ERR;
    return mask;
}

static void tcp_deliver_payload(Socket* s, uint32_t seq, const uint8_t* payload,
                                uint32_t payload_len, uint64_t now,
                                int* send_ack, int* state_changed) {
    if (payload_len > 0) {
        int32_t behind = (int32_t)(s->ack_num - seq);
        if (behind > 0) {
            uint32_t trim = (uint32_t)behind;
            if (trim >= payload_len) {
                payload_len = 0;
                *send_ack = 1;
            } else {
                payload += trim;
                payload_len -= trim;
                seq = s->ack_num;
            }
        }
    }

    if (payload_len > 0 && seq == s->ack_num) {
        if (tcpip_ensure_recv_buf(s) == 0) {
            uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
            uint32_t copy = payload_len <= space ? payload_len : space;
            if (copy > 0) {
                tcpip_ring_write(s->recv_buf, s->recv_buf_head, s->recv_buf_len,
                                 payload, copy);
                s->recv_buf_len += copy;
                s->ack_num += copy;
                *state_changed = 1;
            }
            if (tcp_ooo_drain(s) > 0) {
                *state_changed = 1;
                *send_ack = 1;
            }
            // RFC 5681 §4.2 Delayed ACK: ACK at least every 2nd segment,
            // otherwise arm a 20 ms delayed-ACK timer to allow piggybacking.
            s->ack_packets++;
            if (s->ack_packets >= 2U
                || (SOCK_BUF_CAP - s->recv_buf_len) < (TCP_WINDOW / 2U)) {
                *send_ack = 1;
            } else {
                s->ack_pending = 1;
                if (s->ack_deadline == 0) {
                    s->ack_deadline = now + TCP_DELAYED_ACK_MS;
                }
                tcpip_mask_set(g_ack_pending_mask, tcpip_socket_index(s));
            }
        } else {
            *send_ack = 1;
        }
    } else if (payload_len > 0) {
        uint32_t ahead = seq - s->ack_num;
        uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
        if ((int32_t)ahead > 0 && ahead + payload_len <= space
            && payload_len <= TCP_OOO_DATA_MAX) {
            tcp_ooo_store(s, seq, payload, (uint16_t)payload_len);
        }
        *send_ack = 1;
    }
}

static void tcp_send_raw_rst(int is_v6, uint32_t src_ip, uint32_t dst_ip,
                             const uint8_t* src_ip6, const uint8_t* dst_ip6,
                             uint16_t src_port, uint16_t dst_port,
                             uint32_t seq, uint32_t ack, uint8_t flags) {
    if (is_v6) {
        (void)tcp_send_segment_v6_ex(src_ip6, dst_ip6, src_port, dst_port,
                                     seq, ack, flags, NULL, 0, NULL, 0,
                                     (uint16_t)TCP_WINDOW);
    } else {
        (void)tcp_send_segment_v4_ex(src_ip, dst_ip, src_port, dst_port,
                                     seq, ack, flags, NULL, 0, NULL, 0,
                                     (uint16_t)TCP_WINDOW);
    }
}

static uint32_t tcp_decode_peer_wnd(const Socket* s, uint16_t peer_win) {
    if (!s || !s->wscale_enabled) return (uint32_t)peer_win;
    uint32_t w = (uint32_t)peer_win << s->snd_wscale;
    if (w > 0x40000000U) w = 0x40000000U;
    return w;
}

static void tcp_process_common(int is_v6, uint32_t src_ip, uint32_t dst_ip,
                               const uint8_t* src_ip6, const uint8_t* dst_ip6,
                               const uint8_t* data, uint32_t len) {
    const TcpHeader* tcp = (const TcpHeader*)data;
    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);
    uint32_t ack = ntohl(tcp->ack_num);
    uint8_t flags = tcp->flags;
    uint16_t peer_win = ntohs(tcp->window);

    uint8_t hdr_size = (uint8_t)((tcp->data_offset >> 4) * 4U);
    if (hdr_size < sizeof(TcpHeader) || hdr_size > len) return;
    const uint8_t* payload = data + hdr_size;
    uint32_t payload_len = len - hdr_size;

    // RFC 5961 RST validation (SN-NET-03).
    if (flags & TCP_RST) {
        Socket* s = is_v6
            ? tcp_find_socket6(dst_ip6, dst_port, src_ip6, src_port)
            : tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (!s || s->tcp_state == TCP_LISTEN) return;
        if (s->tcp_state == TCP_SYN_SENT) {
            if (!(flags & TCP_ACK) || ack != s->seq_num) return;
            tcpip_free_ooo_queue(s);
            tcpip_tcp_hash_remove(s);
            tcp_clear_ack_pending(s);
            s->last_error = NEVA_STATUS_ACCESS_DENIED;
            s->tcp_state = TCP_CLOSED;
            s->retransmit_time = 0;
            s->linger_deadline = 0;
            if (s->refcount == 0) {
                tcpip_notify_socket_now(s);
                tcpip_socket_teardown(s);
            } else {
                tcpip_notify_socket(s);
            }
            return;
        }
        uint32_t rcv_wnd = SOCK_BUF_CAP - s->recv_buf_len;
        if (!tcp_seq_in_window(seq, s->ack_num, rcv_wnd)) {
            return;
        }
        if (seq != s->ack_num) {
            tcpip_tcp_send_sock_ack(s);
            return;
        }
        tcpip_free_ooo_queue(s);
        tcpip_tcp_hash_remove(s);
        tcp_clear_ack_pending(s);
        s->last_error = NEVA_STATUS_PEER_CLOSED;
        s->tcp_state = TCP_CLOSED;
        s->retransmit_time = 0;
        s->syn_rcvd_deadline = 0;
        s->linger_deadline = 0;
        if (s->refcount == 0) {
            tcpip_notify_socket_now(s);
            tcpip_socket_teardown(s);
        } else {
            tcpip_notify_socket(s);
        }
        return;
    }

    if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
        Socket* ls = is_v6
            ? tcp_find_socket6(dst_ip6, dst_port, src_ip6, src_port)
            : tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (ls && ls->tcp_state == TCP_SYN_RECEIVED && seq == ls->ack_num - 1U) {
            tcpip_tcp_send_sock_segment_win(ls, ls->seq_num - 1U, ls->ack_num,
                                            TCP_SYN | TCP_ACK, NULL, 0,
                                            (uint16_t)TCP_WINDOW);
            return;
        }
        if (!ls || ls->tcp_state != TCP_LISTEN) {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, 0, seq + payload_len + 1U,
                             TCP_RST | TCP_ACK);
            return;
        }
        int idx = -1;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (!g_sockets[i].active) { idx = i; break; }
        }
        if (idx < 0 || ls->pending_count >= MAX_PENDING_CONNS) {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, 0, seq + payload_len + 1U,
                             TCP_RST | TCP_ACK);
            return;
        }

        uint8_t next_gen = g_slot_gen[idx] >= SOCKET_ID_GEN_MAX
            ? 1U : (uint8_t)(g_slot_gen[idx] + 1U);
        g_slot_gen[idx] = next_gen;

        Socket* ns = &g_sockets[idx];
        memset(ns, 0, sizeof(*ns));
        ns->active = 1;
        ns->refcount = 1;
        ns->generation = next_gen;
        ns->type = SOCK_STREAM;
        ns->family = ls->family;
        ns->v6only = ls->v6only;
        ns->peer_is_v6 = (uint8_t)(is_v6 ? 1 : 0);
        ns->owner_tid = ls->owner_tid;
        ns->owner_tgid = ls->owner_tgid;
        ns->owner_uid = ls->owner_uid;
        ns->owners[0] = ls->owner_tgid;
        ns->owner_count = ls->owner_tgid ? 1 : 0;
        ns->parent_idx = tcpip_socket_index(ls);
        ns->hash_next = -1;
        ns->udp_head = -1;
        ns->udp_tail = -1;
        ns->ooo_head = -1;
        ns->local_port = dst_port;
        ns->remote_port = src_port;
        if (is_v6) {
            memcpy(ns->local_ip6, dst_ip6, 16);
            memcpy(ns->remote_ip6, src_ip6, 16);
        } else {
            ns->local_ip = dst_ip;
            ns->remote_ip = src_ip;
            net_ipv6_from_v4mapped(dst_ip, ns->local_ip6);
            net_ipv6_from_v4mapped(src_ip, ns->remote_ip6);
        }
        tcpip_mask_set(g_active_sock_mask, idx);
        ns->tcp_state = TCP_SYN_RECEIVED;
        tcpip_socket_init_tcp_cc(ns);

        // Parse peer SYN options (MSS, RFC 7323 WScale, RFC 2018 SACK-Permitted).
        if (hdr_size > sizeof(TcpHeader)) {
            TcpParsedOpts opts;
            tcp_parse_options(data + sizeof(TcpHeader),
                              (uint32_t)(hdr_size - sizeof(TcpHeader)), &opts);
            if (opts.has_mss) {
                ns->peer_mss = tcp_clamp_mss(opts.mss, tcp_local_mss(ns));
                uint32_t iw = 10U * (uint32_t)ns->peer_mss;
                ns->cwnd = iw < SOCK_BUF_CAP ? iw : SOCK_BUF_CAP;
            }
            if (opts.has_wscale) {
                ns->wscale_enabled = 1;
                ns->snd_wscale = opts.wscale;
                ns->rcv_wscale = 0;
            }
            if (opts.sack_permitted) {
                ns->sack_enabled = 1;
            }
        }
        ns->snd_wnd = peer_win; // RFC 7323: SYN window is unscaled.

        uint32_t isn = is_v6
            ? tcpip_generate_isn6(dst_ip6, dst_port, src_ip6, src_port)
            : tcpip_generate_isn(dst_ip, dst_port, src_ip, src_port);
        uint64_t now = tcpip_uptime_ms();
        ns->ack_num = seq + 1U;
        ns->seq_num = isn + 1U;
        ns->send_una_seq = ns->seq_num;
        ns->retransmit_count = 0;
        ns->retransmit_time = now + TCP_RTO_INIT_MS;
        ns->syn_rcvd_deadline = now + TCP_SYN_RCVD_TIMEOUT_MS;
        ns->rtt_measuring = 1;
        ns->rtt_seq = isn;
        ns->rtt_time = now;

        tcpip_tcp_hash_add(ns);
        tcpip_tcp_send_sock_segment_win(ns, isn, ns->ack_num,
                                        TCP_SYN | TCP_ACK, NULL, 0,
                                        (uint16_t)TCP_WINDOW);
        ls->pending[ls->pending_count++] = idx;
        return;
    }

    Socket* s = is_v6
        ? tcp_find_socket6(dst_ip6, dst_port, src_ip6, src_port)
        : tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
    if (!s || s->tcp_state == TCP_LISTEN) {
        if (flags & TCP_ACK) {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, ack, 0, TCP_RST);
        } else {
            tcp_send_raw_rst(is_v6, dst_ip, src_ip, dst_ip6, src_ip6,
                             dst_port, src_port, 0,
                             seq + payload_len + ((flags & TCP_FIN) ? 1U : 0U),
                             TCP_RST | TCP_ACK);
        }
        return;
    }

    switch (s->tcp_state) {
    case TCP_SYN_SENT:
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            if (ack != s->seq_num) {
                tcpip_tcp_send_sock_rst(s, ack);
                return;
            }
            if (s->rtt_measuring && s->retransmit_count == 0) {
                uint64_t now = tcpip_uptime_ms();
                tcp_rtt_update(s, now >= s->rtt_time ? (uint32_t)(now - s->rtt_time) : 1U);
                s->rtt_measuring = 0;
            }
            if (hdr_size > sizeof(TcpHeader)) {
                TcpParsedOpts opts;
                tcp_parse_options(data + sizeof(TcpHeader),
                                  (uint32_t)(hdr_size - sizeof(TcpHeader)), &opts);
                if (opts.has_mss) {
                    s->peer_mss = tcp_clamp_mss(opts.mss, tcp_local_mss(s));
                    uint32_t iw = 10U * (uint32_t)s->peer_mss;
                    s->cwnd = iw < SOCK_BUF_CAP ? iw : SOCK_BUF_CAP;
                }
                if (opts.has_wscale) {
                    s->wscale_enabled = 1;
                    s->snd_wscale = opts.wscale;
                    s->rcv_wscale = 0;
                }
                if (opts.sack_permitted) {
                    s->sack_enabled = 1;
                }
            }
            s->ack_num = seq + 1U;
            s->send_una_seq = s->seq_num;
            s->snd_wnd = peer_win; // RFC 7323: SYN-ACK window is unscaled.
            s->tcp_state = TCP_ESTABLISHED;
            s->retransmit_count = 0;
            s->retransmit_time = 0;
            tcpip_tcp_send_sock_ack(s);
            tcpip_notify_socket(s);
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_ACK) {
            if (ack != s->seq_num) {
                tcpip_tcp_send_sock_rst(s, ack);
                return;
            }
            if (!tcp_seq_in_window(seq, s->ack_num, (SOCK_BUF_CAP - s->recv_buf_len) + 1U)) {
                tcpip_tcp_send_sock_ack(s);
                return;
            }
            uint64_t now = tcpip_uptime_ms();
            if (s->rtt_measuring && s->retransmit_count == 0) {
                tcp_rtt_update(s, now >= s->rtt_time ? (uint32_t)(now - s->rtt_time) : 1U);
                s->rtt_measuring = 0;
            }
            s->snd_wnd = tcp_decode_peer_wnd(s, peer_win);
            s->tcp_state = TCP_ESTABLISHED;
            s->retransmit_count = 0;
            s->retransmit_time = 0;
            s->syn_rcvd_deadline = 0;
            if (payload_len > 0 || (flags & TCP_FIN)) {
                int send_ack = 0;
                int state_changed = 0;
                if (payload_len > 0) {
                    tcp_deliver_payload(s, seq, payload, payload_len, now,
                                        &send_ack, &state_changed);
                }
                if ((flags & TCP_FIN) && seq + payload_len == s->ack_num) {
                    s->ack_num++;
                    s->tcp_state = TCP_CLOSE_WAIT;
                    send_ack = 1;
                }
                if (send_ack) {
                    tcpip_tcp_send_sock_ack(s);
                }
            }
            tcpip_notify_socket(s);
        }
        break;

    case TCP_ESTABLISHED:
    case TCP_CLOSE_WAIT:
    case TCP_FIN_WAIT_1:
    case TCP_FIN_WAIT_2: {
        int send_ack = 0;
        int state_changed = 0;
        uint64_t now = tcpip_uptime_ms();

        if (flags & TCP_ACK) {
            uint32_t old_wnd = s->snd_wnd;
            uint32_t decoded_wnd = tcp_decode_peer_wnd(s, peer_win);
            s->snd_wnd = decoded_wnd;

            TcpParsedOpts ack_opts;
            ack_opts.sack_count = 0;
            if (s->sack_enabled && hdr_size > sizeof(TcpHeader)) {
                tcp_parse_options(data + sizeof(TcpHeader),
                                  (uint32_t)(hdr_size - sizeof(TcpHeader)),
                                  &ack_opts);
            }

            if (decoded_wnd > 0 && s->persist_active) {
                tcp_exit_persist(s);
            }

            if (s->send_buf_len > 0) {
                uint32_t fin_extra = (!s->fin_pending
                                      && (s->tcp_state == TCP_FIN_WAIT_1
                                          || s->tcp_state == TCP_LAST_ACK))
                    ? 1U : 0U;
                uint32_t sent_bytes = (s->snd_nxt_off == 0U && s->persist_probe_sent)
                    ? 1U : s->snd_nxt_off;
                int32_t diff = (int32_t)(ack - s->send_una_seq);
                if (diff > 0 && (uint32_t)diff <= sent_bytes + fin_extra) {
                    uint32_t mss = tcp_sock_mss(s);
                    uint32_t total_acked = (uint32_t)diff;
                    uint32_t acked = total_acked > sent_bytes
                        ? sent_bytes : total_acked;
                    if (s->rtt_measuring && s->retransmit_count == 0
                        && !s->persist_probe_sent
                        && (int32_t)(ack - s->rtt_seq) > 0) {
                        uint32_t r = now >= s->rtt_time
                            ? (uint32_t)(now - s->rtt_time) : 1U;
                        tcp_rtt_update(s, r);
                        s->rtt_measuring = 0;
                    }
                    s->send_buf_len -= acked;
                    // SILT-H32: reset ring head to 0 when drained so small flows
                    // remain resident in page 0 instead of faulting all 16 pages.
                    if (s->send_buf_len == 0) {
                        s->send_buf_head = 0;
                    } else {
                        s->send_buf_head = (s->send_buf_head + acked) & SOCK_BUF_MASK;
                    }
                    s->send_una_seq += total_acked;
                    if (s->snd_nxt_off >= acked) {
                        s->snd_nxt_off -= acked;
                    } else {
                        s->snd_nxt_off = 0U;
                        s->seq_num = s->send_una_seq;
                    }
                    s->persist_probe_sent = 0;
                    if (s->snd_nxt_off == 0
                        || (s->has_small_in_flight
                            && (int32_t)(ack - s->snd_small_seq) >= 0)) {
                        s->has_small_in_flight = 0;
                    }
                    s->retransmit_count = 0;

                    tcp_sack_trim_una(s);
                    if (ack_opts.sack_count > 0U) {
                        tcp_sack_record_blocks(s, ack_opts.sack_blocks,
                                               ack_opts.sack_count);
                    }

                    // RFC 6582 NewReno + RFC 6675 SACK + RFC 3465 ABC.
                    int partial_retransmit = 0;
                    if (s->in_recovery) {
                        if ((int32_t)(ack - s->recover_seq) >= 0) {
                            // Full ACK exits fast recovery.
                            s->in_recovery = 0;
                            s->dup_ack_count = 0;
                            s->cwnd = s->ssthresh;
                            s->bytes_acked = 0;
                            tcpip_tcp_sack_clear(s);
                        } else {
                            // Partial ACK stays in recovery and retransmits next hole.
                            if (s->cwnd > acked) s->cwnd -= acked;
                            else s->cwnd = mss;
                            if (acked >= mss) s->cwnd += mss;
                            if (s->cwnd < mss) s->cwnd = mss;
                            partial_retransmit = 1;
                        }
                    } else if (s->cwnd < s->ssthresh) {
                        uint32_t abc_cap = 2U * mss;
                        uint32_t inc = acked < abc_cap ? acked : abc_cap;
                        s->cwnd += inc;
                        s->dup_ack_count = 0;
                    } else {
                        s->bytes_acked += acked;
                        if (s->bytes_acked >= s->cwnd) {
                            s->bytes_acked -= s->cwnd;
                            s->cwnd += mss;
                        }
                        s->dup_ack_count = 0;
                    }
                    if (s->cwnd > SOCK_BUF_CAP) s->cwnd = SOCK_BUF_CAP;

                    if (s->send_buf_len == 0) {
                        tcp_exit_persist(s);
                        tcpip_tcp_sack_clear(s);
                        s->retransmit_time = 0;
                    } else if (decoded_wnd == 0U && s->snd_nxt_off == 0U) {
                        s->persist_probes = 0;
                        tcp_enter_persist(s, now);
                    } else {
                        s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
                    }
                    state_changed = 1;

                    if (s->send_buf_len == 0 && s->refcount == 0 && s->send_buf) {
                        tcpip_release_send_buf(s);
                    }

                    if (partial_retransmit && s->send_buf_len > 0) {
                        if (s->sack_enabled && s->sack_scoreboard_count > 0U) {
                            if (tcp_sack_retransmit_next(s) == 0) {
                                tcpip_tcp_retransmit_una(s);
                            }
                        } else {
                            tcpip_tcp_retransmit_una(s);
                        }
                    }
                    tcpip_tcp_transmit(s);
                } else if (diff == 0 && decoded_wnd == 0U && s->snd_nxt_off == 0U) {
                    // Peer is alive and confirming zero receive window: keep persist
                    // probing without triggering dup-ACK fast retransmit or RTO abort.
                    s->persist_probes = 0;
                    tcp_enter_persist(s, now);
                } else if (diff == 0 && payload_len == 0
                           && !(flags & (TCP_SYN | TCP_FIN))
                           && s->snd_nxt_off > 0 && decoded_wnd > 0U
                           && (decoded_wnd == old_wnd || ack_opts.sack_count > 0U)) {
                    uint32_t mss = tcp_sock_mss(s);
                    if (ack_opts.sack_count > 0U) {
                        tcp_sack_record_blocks(s, ack_opts.sack_blocks,
                                               ack_opts.sack_count);
                    }
                    if (s->dup_ack_count < 255U) s->dup_ack_count++;
                    uint32_t sacked_bytes = tcp_sack_sacked_bytes(s);
                    int sack_trigger = (s->sack_enabled && sacked_bytes >= 3U * mss);
                    if (!s->in_recovery
                        && (s->dup_ack_count >= 3U || sack_trigger)) {
                        uint32_t half = s->snd_nxt_off / 2U;
                        s->ssthresh = half > (2U * mss) ? half : (2U * mss);
                        s->cwnd = s->ssthresh + 3U * mss;
                        if (s->cwnd > SOCK_BUF_CAP) s->cwnd = SOCK_BUF_CAP;
                        s->in_recovery = 1;
                        s->recover_seq = s->send_una_seq + s->snd_nxt_off;
                        s->sack_rexmit_seq = s->send_una_seq;
                        s->bytes_acked = 0;
                        s->rtt_measuring = 0;
                        if (s->sack_enabled && s->sack_scoreboard_count > 0U) {
                            if (tcp_sack_retransmit_next(s) == 0) {
                                tcpip_tcp_retransmit_una(s);
                            }
                        } else {
                            tcpip_tcp_retransmit_una(s);
                        }
                        s->retransmit_time = now + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
                    } else if (s->in_recovery) {
                        if (s->sack_enabled && s->sack_scoreboard_count > 0U) {
                            uint32_t pipe = s->snd_nxt_off > sacked_bytes
                                ? (s->snd_nxt_off - sacked_bytes) : 0U;
                            int sent_hole = 0;
                            while (pipe < s->cwnd) {
                                int rc = tcp_sack_retransmit_next(s);
                                if (rc <= 0) break;
                                sent_hole = 1;
                                pipe += mss;
                            }
                            if (!sent_hole) {
                                tcpip_tcp_transmit(s);
                            }
                        } else {
                            s->cwnd += mss;
                            if (s->cwnd > SOCK_BUF_CAP) s->cwnd = SOCK_BUF_CAP;
                            tcpip_tcp_transmit(s);
                        }
                    }
                } else if (diff == 0 && decoded_wnd > old_wnd
                           && s->send_buf_len > s->snd_nxt_off) {
                    tcpip_tcp_transmit(s);
                }
            }
        }

        if (s->tcp_state != TCP_CLOSE_WAIT) {
            tcp_deliver_payload(s, seq, payload, payload_len, now,
                                &send_ack, &state_changed);
        }

        if ((flags & TCP_FIN) && s->tcp_state != TCP_CLOSE_WAIT) {
            if (seq + payload_len == s->ack_num) {
                s->ack_num++;
                send_ack = 1;
                state_changed = 1;
                if (s->tcp_state == TCP_ESTABLISHED) {
                    s->tcp_state = TCP_CLOSE_WAIT;
                } else if (s->tcp_state == TCP_FIN_WAIT_1) {
                    int fin_acked = ((flags & TCP_ACK) != 0 && !s->fin_pending
                                     && s->send_buf_len == 0 && ack == s->seq_num);
                    s->tcp_state = fin_acked ? TCP_TIME_WAIT : TCP_CLOSING;
                    if (s->tcp_state == TCP_TIME_WAIT) {
                        s->retransmit_time = now + 1000U;
                        s->linger_deadline = 0;
                    } else {
                        if (s->retransmit_time == 0 && !s->persist_active) {
                            s->retransmit_time = now
                                + (s->rto_ms ? s->rto_ms : TCP_RTO_INIT_MS);
                        }
                        if (s->refcount == 0) {
                            s->linger_deadline = now + 3000U;
                        }
                    }
                } else if (s->tcp_state == TCP_FIN_WAIT_2) {
                    s->tcp_state = TCP_TIME_WAIT;
                    s->retransmit_time = now + 1000U;
                    s->linger_deadline = 0;
                }
            } else {
                send_ack = 1;
            }
        } else if (s->tcp_state == TCP_FIN_WAIT_1 && (flags & TCP_ACK)
                   && !s->fin_pending && s->send_buf_len == 0
                   && ack == s->seq_num) {
            s->tcp_state = TCP_FIN_WAIT_2;
            s->retransmit_count = 0;
            s->retransmit_time = 0;
            s->linger_deadline = (s->refcount == 0) ? (now + 3000U) : 0;
            state_changed = 1;
        }

        if (send_ack) {
            tcpip_tcp_send_sock_ack(s);
        }
        if (state_changed) tcpip_notify_socket(s);
        break;
    }

    case TCP_CLOSING:
        if ((flags & TCP_FIN)
            && tcp_seq_in_window(seq, s->ack_num - 1U, (SOCK_BUF_CAP - s->recv_buf_len) + 2U)) {
            tcpip_tcp_send_sock_ack(s);
        }
        if ((flags & TCP_ACK) && s->send_buf_len > 0) {
            uint32_t fin_extra = s->fin_pending ? 0U : 1U;
            uint32_t sent_bytes = (s->snd_nxt_off == 0U && s->persist_probe_sent)
                ? 1U : s->snd_nxt_off;
            int32_t diff = (int32_t)(ack - s->send_una_seq);
            if (diff > 0 && (uint32_t)diff <= sent_bytes + fin_extra) {
                uint32_t total_acked = (uint32_t)diff;
                uint32_t acked = total_acked > sent_bytes
                    ? sent_bytes : total_acked;
                s->send_buf_len -= acked;
                if (s->send_buf_len == 0) {
                    s->send_buf_head = 0;
                    tcp_exit_persist(s);
                } else {
                    s->send_buf_head = (s->send_buf_head + acked) & SOCK_BUF_MASK;
                }
                s->send_una_seq += total_acked;
                if (s->snd_nxt_off >= acked) {
                    s->snd_nxt_off -= acked;
                } else {
                    s->snd_nxt_off = 0U;
                    s->seq_num = s->send_una_seq;
                }
                s->persist_probe_sent = 0;
                s->snd_wnd = tcp_decode_peer_wnd(s, peer_win);
                s->retransmit_count = 0;
                tcpip_tcp_transmit(s);
            }
        }
        if ((flags & TCP_ACK) && !s->fin_pending && s->send_buf_len == 0
            && ack == s->seq_num
            && tcp_seq_in_window(seq, s->ack_num, (SOCK_BUF_CAP - s->recv_buf_len) + 1U)) {
            uint64_t now = tcpip_uptime_ms();
            tcp_exit_persist(s);
            s->tcp_state = TCP_TIME_WAIT;
            s->retransmit_count = 0;
            s->retransmit_time = now + 1000U;
            s->linger_deadline = 0;
            if (s->refcount == 0 && s->send_buf) {
                tcpip_release_send_buf(s);
            }
            tcpip_notify_socket(s);
        }
        break;

    case TCP_LAST_ACK:
        if ((flags & TCP_ACK) && s->send_buf_len > 0) {
            uint32_t fin_extra = s->fin_pending ? 0U : 1U;
            int32_t diff = (int32_t)(ack - s->send_una_seq);
            if (diff > 0 && (uint32_t)diff <= s->snd_nxt_off + fin_extra) {
                uint32_t total_acked = (uint32_t)diff;
                uint32_t acked = total_acked > s->snd_nxt_off
                    ? s->snd_nxt_off : total_acked;
                s->send_buf_len -= acked;
                if (s->send_buf_len == 0) {
                    s->send_buf_head = 0;
                } else {
                    s->send_buf_head = (s->send_buf_head + acked) & SOCK_BUF_MASK;
                }
                s->send_una_seq += total_acked;
                s->snd_nxt_off -= acked;
                s->snd_wnd = tcp_decode_peer_wnd(s, peer_win);
                s->retransmit_count = 0;
                tcpip_tcp_transmit(s);
            }
        }
        if ((flags & TCP_ACK) && !s->fin_pending && s->send_buf_len == 0
            && ack == s->seq_num
            && tcp_seq_in_window(seq, s->ack_num, (SOCK_BUF_CAP - s->recv_buf_len) + 1U)) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) {
                tcpip_notify_socket_now(s);
                tcpip_socket_teardown(s);
            } else {
                tcpip_notify_socket(s);
            }
        }
        break;

    case TCP_TIME_WAIT:
        if ((flags & TCP_FIN)
            && tcp_seq_in_window(seq, s->ack_num - 1U, (SOCK_BUF_CAP - s->recv_buf_len) + 2U)) {
            tcpip_tcp_send_sock_ack(s);
        }
        break;

    default:
        break;
    }
}

void tcpip_tcp_process_ex(uint32_t src_ip, uint32_t dst_ip,
                          const uint8_t* data, uint32_t len,
                          int trusted_loopback) {
    if (!data || len < sizeof(TcpHeader)) return;
    // Verify inbound TCPv4 pseudo-header checksum on external frames (SN-NET-02).
    if (!trusted_loopback && tcp_checksum(src_ip, dst_ip, data, len) != 0) return;
    tcp_process_common(0, src_ip, dst_ip, NULL, NULL, data, len);
}

void tcpip_tcp_process(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t* data, uint32_t len) {
    tcpip_tcp_process_ex(src_ip, dst_ip, data, len, 0);
}

void tcpip_tcp6_process_ex(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                           const uint8_t* data, uint32_t len,
                           int trusted_loopback) {
    if (!src_ip6 || !dst_ip6 || !data || len < sizeof(TcpHeader)) return;
    // Verify inbound TCPv6 pseudo-header checksum on external frames (SN-NET-02).
    if (!trusted_loopback
        && net_ipv6_upper_checksum(src_ip6, dst_ip6, IP_PROTO_TCP, data, len) != 0) {
        return;
    }
    tcp_process_common(1, 0, 0, src_ip6, dst_ip6, data, len);
}

void tcpip_tcp6_process(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        const uint8_t* data, uint32_t len) {
    tcpip_tcp6_process_ex(src_ip6, dst_ip6, data, len, 0);
}

void tcpip_tcp_flush_acks(uint64_t now, int force_all) {
    if (!tcpip_mask_any(g_ack_pending_mask)) return;
    uint64_t words[SOCK_MASK_WORDS];
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        words[word] = g_ack_pending_mask[word];
    }
    for (int word = 0; word < SOCK_MASK_WORDS; word++) {
        uint64_t bits = words[word];
        while (bits) {
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1ULL;
            Socket* s = &g_sockets[(word << 6) + bit];
            if (!s->active || s->type != SOCK_STREAM || !s->ack_pending) {
                tcpip_mask_clear(g_ack_pending_mask, (word << 6) + bit);
                continue;
            }
            if (!force_all && s->ack_deadline > 0 && now < s->ack_deadline) {
                continue;
            }
            tcp_clear_ack_pending(s);
            if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT
                || s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2) {
                (void)tcp_send_sock_segment_rc(s, s->seq_num, s->ack_num, TCP_ACK,
                                               NULL, 0, tcpip_socket_window(s));
            }
        }
    }
}
