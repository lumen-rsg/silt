#include "tcpipd_internal.h"

uint64_t tcpip_uptime_ms(void) {
    return g_system_h ? sys_rpc(g_system_h, SYSTEM_RPC_UPTIME, 0, 0) : 0;
}

void tcpip_notify_state(void) {
    if (g_state_event) {
        (void)sys_event_signal(g_state_event, 64);
        (void)sys_handle_close(g_state_event);
        g_state_event = 0;
    }
}

uint16_t tcpip_compute_checksum(const uint8_t* data, uint32_t len) {
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) sum += (uint32_t)data[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)~sum;
}

void tcpip_checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len) {
    while (len > 1) {
        *sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) *sum += (uint32_t)data[0] << 8;
}


int tcpip_net_send(const uint8_t* frame, uint32_t len) {
    if (!g_net_ring || !frame || len == 0 || len > NEVA_PACKET_BYTES_MAX
        || g_net_ring->magic != NEVA_PACKET_RING_MAGIC
        || g_net_ring->tx_producer - g_net_ring->tx_consumer
               >= NEVA_PACKET_RING_DEPTH) {
        return -1;
    }
    uint32_t slot = g_net_ring->tx_producer % NEVA_PACKET_RING_DEPTH;
    uint32_t offset = neva_packet_tx_data_offset(slot);
    NevaPacketDescriptorV1* descriptors =
        (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring));
    memcpy((uint8_t*)g_net_ring + offset, frame, len);
    descriptors[slot] = (NevaPacketDescriptorV1){
        .packet_id = g_net_packet_id++,
        .length = (uint16_t)len,
        .flags = NEVA_PACKET_FLAG_TX,
        .data_offset = offset,
    };
    if (g_net_packet_id == 0) g_net_packet_id = 1;
    __asm__ volatile("dmb ish" ::: "memory");
    g_net_ring->tx_producer++;
    NevaServiceResult kicked = sys_service_call(
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    __asm__ volatile("dmb ish" ::: "memory");
    return kicked.status == NEVA_STATUS_OK
            && descriptors[slot].status == NEVA_STATUS_OK
        ? 0 : -1;
}

int tcpip_net_recv(uint8_t* buf, uint32_t size) {
    if (!g_net_ring || !buf || size == 0) return -1;
    if (g_net_ring->rx_consumer == g_net_ring->rx_producer) {
        (void)sys_service_call(g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0,
                               NEVA_DEADLINE_INFINITE);
    }
    __asm__ volatile("dmb ish" ::: "memory");
    if (g_net_ring->rx_consumer == g_net_ring->rx_producer) return 0;
    uint32_t slot = g_net_ring->rx_consumer % NEVA_PACKET_RING_DEPTH;
    NevaPacketDescriptorV1* descriptors =
        (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring))
        + NEVA_PACKET_RING_DEPTH;
    NevaPacketDescriptorV1 descriptor = descriptors[slot];
    if (descriptor.flags != NEVA_PACKET_FLAG_RX || descriptor.length == 0
        || descriptor.length > NEVA_PACKET_BYTES_MAX
        || descriptor.length > size
        || descriptor.data_offset != neva_packet_rx_data_offset(slot)) {
        return -1;
    }
    memcpy(buf, (uint8_t*)g_net_ring + descriptor.data_offset, descriptor.length);
    g_net_ring->rx_consumer++;
    return (int)descriptor.length;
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
    return g_net_ring && g_net_ring != (void*)-1
            && opened.status == NEVA_STATUS_OK
        ? 0 : -1;
}

