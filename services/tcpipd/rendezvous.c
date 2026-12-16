#include "tcpipd_internal.h"
#include "byte_stream.h"

#define TCPIP_RENDEZVOUS_MAX 128U

typedef struct {
    int active;
    uint64_t lo;
    uint64_t hi;
    uint32_t handle;
} TcpipRendezvousSlot;

static TcpipRendezvousSlot g_rendezvous[TCPIP_RENDEZVOUS_MAX];

static int is_dead_stream(uint32_t handle) {
    int64_t query = (int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    if (query >= 0 && ((uint64_t)query & NEVA_BYTE_STREAM_PEER_CLOSED) != 0) {
        return 1;
    }
    return 0;
}

static void reap_dead_slots(void) {
    for (uint32_t i = 0; i < TCPIP_RENDEZVOUS_MAX; i++) {
        if (!g_rendezvous[i].active) continue;
        if (is_dead_stream(g_rendezvous[i].handle)) {
            (void)sys_handle_close(g_rendezvous[i].handle);
            g_rendezvous[i] = (TcpipRendezvousSlot){ 0 };
        }
    }
}

static int find_slot(uint64_t lo, uint64_t hi) {
    for (uint32_t i = 0; i < TCPIP_RENDEZVOUS_MAX; i++) {
        if (g_rendezvous[i].active && g_rendezvous[i].lo == lo
            && g_rendezvous[i].hi == hi) {
            return (int)i;
        }
    }
    return -1;
}

int64_t tcpip_rendezvous_register(uint64_t lo, uint64_t hi, uint32_t handle) {
    if ((lo == 0 && hi == 0) || !handle) {
        if (handle) (void)sys_handle_close(handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    reap_dead_slots();
    if (find_slot(lo, hi) >= 0) {
        (void)sys_handle_close(handle);
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    for (uint32_t i = 0; i < TCPIP_RENDEZVOUS_MAX; i++) {
        if (!g_rendezvous[i].active) {
            g_rendezvous[i] = (TcpipRendezvousSlot){
                .active = 1,
                .lo = lo,
                .hi = hi,
                .handle = handle,
            };
            return NEVA_STATUS_OK;
        }
    }
    (void)sys_handle_close(handle);
    return NEVA_STATUS_LIMIT_REACHED;
}

int64_t tcpip_rendezvous_lookup(uint64_t lo, uint64_t hi, uint32_t* dup_out) {
    if (!dup_out || (lo == 0 && hi == 0)) return NEVA_STATUS_INVALID_ARGUMENT;
    *dup_out = NEVA_INVALID_HANDLE;
    reap_dead_slots();
    int idx = find_slot(lo, hi);
    if (idx < 0) return NEVA_STATUS_NOT_FOUND;

    uint32_t dup = sys_handle_dup(
        g_rendezvous[idx].handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
    if (!dup) {
        dup = sys_handle_dup(
            g_rendezvous[idx].handle,
            HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    }
    if (!dup) return NEVA_STATUS_NO_MEMORY;
    *dup_out = dup;
    return NEVA_STATUS_OK;
}

int64_t tcpip_rendezvous_unregister(uint64_t lo, uint64_t hi) {
    if (lo == 0 && hi == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    int idx = find_slot(lo, hi);
    if (idx < 0) return NEVA_STATUS_NOT_FOUND;
    (void)sys_handle_close(g_rendezvous[idx].handle);
    g_rendezvous[idx] = (TcpipRendezvousSlot){ 0 };
    return NEVA_STATUS_OK;
}
