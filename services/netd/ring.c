#include "netd_internal.h"

static NevaPacketDescriptorV1* tx_descriptors(void) {
    return (NevaPacketDescriptorV1*)((uint8_t*)g_client.ring
                                     + sizeof(*g_client.ring));
}

static NevaPacketDescriptorV1* rx_descriptors(void) {
    return tx_descriptors() + NEVA_PACKET_RING_DEPTH;
}

static int ring_valid(void) {
    NevaPacketRingHeaderV1* ring = g_client.ring;
    return ring && ring->magic == NEVA_PACKET_RING_MAGIC
        && ring->version == NEVA_DEVICE_SERVICE_ABI_VERSION
        && ring->header_size == sizeof(*ring)
        && ring->descriptor_size == sizeof(NevaPacketDescriptorV1)
        && ring->queue_depth == NEVA_PACKET_RING_DEPTH
        && ring->generation == g_client.generation
        && ring->flags == 0 && ring->reserved0 == 0
        && ring->reserved[0] == 0 && ring->reserved[1] == 0
        && ring->tx_producer - ring->tx_consumer <= NEVA_PACKET_RING_DEPTH
        && ring->rx_producer - ring->rx_consumer <= NEVA_PACKET_RING_DEPTH;
}

static int tx_one(const uint8_t* frame, uint32_t length) {
    if (!frame || length == 0 || length > NEVA_PACKET_BYTES_MAX) return -1;
    VringDescriptor* descriptors = (VringDescriptor*)(
        g_device.dma + NETD_TX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        g_device.dma + NETD_TX_AVAIL_OFFSET);
    VringUsed* used = (VringUsed*)(g_device.dma + NETD_TX_USED_OFFSET);
    uint32_t header_bytes = virtio_net_header_bytes();
    uint8_t* packet = g_device.dma + NETD_TX_DATA_OFFSET;
    for (uint32_t i = 0; i < header_bytes; i++) packet[i] = 0;
    memcpy(packet + header_bytes, frame, length);
    descriptors[0] = (VringDescriptor){
        .address = g_device.dma_address + NETD_TX_DATA_OFFSET,
        .length = header_bytes,
        .flags = VRING_DESC_F_NEXT,
        .next = 1,
    };
    descriptors[1] = (VringDescriptor){
        .address = g_device.dma_address + NETD_TX_DATA_OFFSET
            + header_bytes,
        .length = length,
    };
    available->ring[g_device.tx_available % NETD_QUEUE_SIZE] = 0;
    memory_barrier();
    g_device.tx_available++;
    available->index = g_device.tx_available;
    memory_barrier();
    reg_write(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        memory_barrier();
        if (used->index != g_device.tx_used) {
            g_device.tx_used = used->index;
            return 0;
        }
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    return -1;
}

NevaStatus netd_process_tx(void) {
    if (!g_client.active || !ring_valid()) {
        g_rejected_packets++;
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaPacketRingHeaderV1* ring = g_client.ring;
    NevaPacketDescriptorV1* descriptors = tx_descriptors();
    NevaStatus status = NEVA_STATUS_OK;
    while (ring->tx_consumer != ring->tx_producer) {
        uint32_t slot = ring->tx_consumer % NEVA_PACKET_RING_DEPTH;
        NevaPacketDescriptorV1 snapshot = descriptors[slot];
        uint32_t expected = neva_packet_tx_data_offset(slot);
        int valid = snapshot.packet_id != 0
            && snapshot.length != 0
            && snapshot.length <= NEVA_PACKET_BYTES_MAX
            && snapshot.flags == NEVA_PACKET_FLAG_TX
            && snapshot.data_offset == expected && snapshot.reserved0 == 0
            && snapshot.reserved1 == 0;
        int result = valid ? tx_one((uint8_t*)ring + expected,
                                    snapshot.length) : -1;
        descriptors[slot].status = result == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
        descriptors[slot].completion_generation++;
        if (result == 0) g_tx_packets++;
        else {
            g_rejected_packets++;
            status = NEVA_STATUS_INVALID_ARGUMENT;
        }
        memory_barrier();
        ring->tx_consumer++;
    }
    return status;
}

void netd_service_irq(void) {
    if (!g_device.irq_handle
        || sys_event_wait(g_device.irq_event, 0, WAIT_NOHANG)
               != NEVA_STATUS_OK) {
        return;
    }
    uint32_t interrupt = reg_read(VIRTIO_MMIO_INTERRUPT_STATUS);
    if (interrupt) reg_write(VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
    g_device.irq_count++;
    NevaIrqCompleteV1 complete = {
        .magic = NEVA_IRQ_COMPLETE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(complete),
        .expected_generation = g_device.irq_generation,
        .observed_count = g_device.irq_count,
    };
    (void)sys_rpc(g_device.irq_handle, IRQ_RPC_COMPLETE,
                  (uint64_t)(uintptr_t)&complete, sizeof(complete));
}

void netd_process_rx(void) {
    VringUsed* used = (VringUsed*)(g_device.dma + NETD_RX_USED_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        g_device.dma + NETD_RX_AVAIL_OFFSET);
    while (g_device.rx_used != used->index) {
        VringUsedElement element =
            used->ring[g_device.rx_used % NETD_QUEUE_SIZE];
        uint32_t descriptor = element.id;
        if (descriptor >= NETD_QUEUE_SIZE) {
            g_rejected_packets++;
            g_device.rx_used++;
            continue;
        }
        uint32_t header_bytes = virtio_net_header_bytes();
        uint8_t* packet = g_device.dma + NETD_RX_DATA_OFFSET
            + descriptor * NETD_RX_SLOT_BYTES;
        uint32_t length = element.length > header_bytes
            ? element.length - header_bytes : 0;
        if (g_client.active && ring_valid() && length != 0
            && length <= NEVA_PACKET_BYTES_MAX
            && g_client.ring->rx_producer - g_client.ring->rx_consumer
                   < NEVA_PACKET_RING_DEPTH) {
            uint32_t slot = g_client.ring->rx_producer
                % NEVA_PACKET_RING_DEPTH;
            uint32_t offset = neva_packet_rx_data_offset(slot);
            memcpy((uint8_t*)g_client.ring + offset,
                   packet + header_bytes, length);
            rx_descriptors()[slot] = (NevaPacketDescriptorV1){
                .packet_id = (uint32_t)(g_rx_packets + 1U),
                .length = (uint16_t)length,
                .flags = NEVA_PACKET_FLAG_RX,
                .data_offset = offset,
                .status = NEVA_STATUS_OK,
                .completion_generation =
                    rx_descriptors()[slot].completion_generation + 1U,
            };
            memory_barrier();
            g_client.ring->rx_producer++;
            g_rx_packets++;
            (void)sys_event_signal(g_client.event_handle, 1);
        } else if (length != 0) {
            g_rejected_packets++;
        }
        available->ring[available->index % NETD_QUEUE_SIZE] =
            (uint16_t)descriptor;
        memory_barrier();
        available->index++;
        g_device.rx_used++;
    }
    memory_barrier();
    reg_write(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
}

void netd_close_client(void) {
    if (g_client.ring) (void)sys_shm_unmap(g_client.ring_handle);
    if (g_client.ring_handle) (void)sys_handle_close(g_client.ring_handle);
    if (g_client.event_handle) (void)sys_handle_close(g_client.event_handle);
    g_client = (NetClient){ 0 };
}

NevaStatus netd_open_ring(const NevaServiceInvocation* call) {
    if (!call || call->payload_length != sizeof(NevaPacketRingOpenV1)
        || !call->handle || !call->second_handle) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaPacketRingOpenV1* open =
        (NevaPacketRingOpenV1*)(uintptr_t)call->arg0;
    if (open->magic != NEVA_PACKET_RING_OPEN_MAGIC
        || open->version != NEVA_DEVICE_SERVICE_ABI_VERSION
        || open->size != sizeof(*open)
        || open->ring_handle == 0 || open->event_handle == 0
        || open->queue_depth != NEVA_PACKET_RING_DEPTH
        || open->maximum_packet_bytes != NEVA_PACKET_BYTES_MAX
        || open->expected_generation != g_device.reset_generation
        || open->flags != 0 || open->reserved[0] != 0
        || open->reserved[1] != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    netd_close_client();
    g_ring_generation++;
    if (g_ring_generation == 0) g_ring_generation++;
    uint32_t ring_handle = sys_handle_dup(
        call->handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    uint32_t event_handle = sys_handle_dup(
        call->second_handle, HANDLE_RIGHT_WRITE);
    void* mapping = ring_handle ? sys_shm_map(ring_handle) : NULL;
    if (!ring_handle || !event_handle || !mapping || mapping == (void*)-1) {
        if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(ring_handle);
        if (ring_handle) (void)sys_handle_close(ring_handle);
        if (event_handle) (void)sys_handle_close(event_handle);
        return NEVA_STATUS_BAD_HANDLE;
    }
    g_client = (NetClient){
        .active = 1,
        .owner_pid = call->caller_pid,
        .ring_handle = ring_handle,
        .event_handle = event_handle,
        .generation = g_ring_generation,
        .ring = (NevaPacketRingHeaderV1*)mapping,
    };
    memset(mapping, 0, NEVA_PACKET_RING_BYTES);
    *g_client.ring = (NevaPacketRingHeaderV1){
        .magic = NEVA_PACKET_RING_MAGIC,
        .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
        .header_size = sizeof(NevaPacketRingHeaderV1),
        .descriptor_size = sizeof(NevaPacketDescriptorV1),
        .queue_depth = NEVA_PACKET_RING_DEPTH,
        .generation = g_client.generation,
        .driver_epoch = g_device.reset_generation,
    };
    return NEVA_STATUS_OK;
}
