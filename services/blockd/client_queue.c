#include "blockd_internal.h"

void blockd_close_client_queue(BlockClientQueue* queue) {
    if (!queue || !queue->active) return;
    if (queue->ring) (void)sys_shm_unmap(queue->ring_handle);
    if (queue->ring_handle) (void)sys_handle_close(queue->ring_handle);
    if (queue->data) (void)sys_shm_unmap(queue->data_handle);
    if (queue->data_handle) (void)sys_handle_close(queue->data_handle);
    *queue = (BlockClientQueue){ 0 };
}

static int process_alive(uint32_t system, uint32_t pid) {
    BlockdProcessInfo processes[64];
    int64_t count = (int64_t)sys_rpc(
        system, SYSTEM_RPC_PROC_LIST,
        (uint64_t)(uintptr_t)processes, sizeof(processes));
    if (count < 0 || count > 64) return 1;
    for (int64_t i = 0; i < count; i++) {
        if (processes[i].pid == pid) return 1;
    }
    return 0;
}

void blockd_reclaim_dead_callers(uint32_t system) {
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        BlockClientQueue* queue = &g_client_queues[i];
        if (!queue->active || process_alive(system, queue->owner_pid)) continue;
        blockd_close_client_queue(queue);
        g_reclaimed_queues++;
    }
}

BlockClientQueue* blockd_find_client_queue(uint64_t object_id) {
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        if (g_client_queues[i].active
            && g_client_queues[i].object_id == object_id) {
            return &g_client_queues[i];
        }
    }
    return NULL;
}

static int descriptor_valid(const BlockClientQueue* queue,
                            const NevaBlockDescriptorV1* descriptor) {
    if (!queue || !descriptor || descriptor->reserved0 != 0
        || descriptor->reserved1 != 0 || descriptor->reserved2 != 0
        || descriptor->request_id == 0
        || (descriptor->flags & ~NEVA_BLOCK_REQUEST_FLAGS_MASK) != 0) {
        return 0;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_FLUSH) {
        return descriptor->flags == 0 && descriptor->sector_count == 0
            && descriptor->data_offset == 0 && descriptor->data_length == 0;
    }
    if (descriptor->opcode != NEVA_BLOCK_OP_READ
        && descriptor->opcode != NEVA_BLOCK_OP_WRITE) {
        return 0;
    }
    uint64_t byte_length = (uint64_t)descriptor->sector_count * 512U;
    return (descriptor->opcode == NEVA_BLOCK_OP_WRITE
            || descriptor->flags == 0)
        && (descriptor->opcode != NEVA_BLOCK_OP_WRITE
            || (queue->flags & NEVA_BLOCK_QUEUE_FLAG_READ_ONLY) == 0)
        && descriptor->sector_count != 0
        && descriptor->sector_count <= queue->maximum_request_sectors
        && descriptor->start_sector < queue->sector_count
        && descriptor->sector_count
               <= queue->sector_count - descriptor->start_sector
        && descriptor->data_length == byte_length
        && descriptor->data_offset <= BLOCKD_CLIENT_DATA_BYTES
        && byte_length <= BLOCKD_CLIENT_DATA_BYTES - descriptor->data_offset;
}

static void process_descriptor(BlockDevice* device, BlockClientQueue* queue,
                               NevaBlockDescriptorV1* descriptor) {
    descriptor->transferred_bytes = 0;
    if (!descriptor_valid(queue, descriptor)) {
        descriptor->status = NEVA_BLOCK_STATUS_INVALID;
        return;
    }
    if (descriptor->opcode == NEVA_BLOCK_OP_FLUSH) {
        descriptor->status = device->flush_supported
            && blockd_submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) == 0
            ? NEVA_BLOCK_STATUS_OK : NEVA_BLOCK_STATUS_IO;
        return;
    }
    uint32_t virtio_type = descriptor->opcode == NEVA_BLOCK_OP_READ
        ? VIRTIO_BLK_T_IN : VIRTIO_BLK_T_OUT;
    uint8_t write_snapshot[BLOCKD_CLIENT_DATA_BYTES];
    if (descriptor->opcode == NEVA_BLOCK_OP_WRITE) {
        memcpy(write_snapshot, queue->data + descriptor->data_offset,
               descriptor->data_length);
    }
    for (uint32_t sector = 0; sector < descriptor->sector_count; sector++) {
        uint8_t* bytes = descriptor->opcode == NEVA_BLOCK_OP_WRITE
            ? write_snapshot + sector * 512U
            : queue->data + descriptor->data_offset + sector * 512U;
        if (blockd_submit(device, virtio_type,
                   queue->start_sector + descriptor->start_sector + sector,
                   bytes) < 0) {
            descriptor->status = NEVA_BLOCK_STATUS_IO;
            return;
        }
        descriptor->transferred_bytes += 512U;
    }
    if ((descriptor->flags & NEVA_BLOCK_REQUEST_FLAG_FUA) != 0
        && (!device->flush_supported
            || blockd_submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) < 0)) {
        descriptor->status = NEVA_BLOCK_STATUS_IO;
        return;
    }
    descriptor->status = NEVA_BLOCK_STATUS_OK;
}

NevaStatus blockd_kick_client_queue(BlockDevice* device,
                                    BlockClientQueue* queue) {
    NevaBlockRingHeaderV1* ring = queue->ring;
    if (!ring || ring->magic != NEVA_BLOCK_RING_MAGIC
        || ring->version != NEVA_BLOCK_ABI_VERSION
        || ring->header_size != sizeof(*ring)
        || ring->descriptor_size != sizeof(NevaBlockDescriptorV1)
        || ring->queue_depth != queue->queue_depth
        || ring->flags != 0 || ring->reserved0 != 0
        || ring->reserved[0] != 0 || ring->reserved[1] != 0
        || ring->queue_generation != queue->generation
        || ring->volume_id != queue->volume_id) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    memory_barrier();
    uint32_t pending = ring->request_producer - ring->request_consumer;
    if (pending > ring->queue_depth
        || ring->completion_producer - ring->completion_consumer
               > ring->queue_depth) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaBlockDescriptorV1* descriptors =
        (NevaBlockDescriptorV1*)((uint8_t*)ring + sizeof(*ring));
    NevaBlockDescriptorV1 snapshots[NEVA_BLOCK_QUEUE_DEPTH_MAX];
    uint32_t base = ring->request_consumer;
    for (uint32_t i = 0; i < pending; i++) {
        snapshots[i] = descriptors[(base + i) % ring->queue_depth];
    }
    for (uint32_t i = 0; i < pending; i++) {
        int conflict = 0;
        for (uint32_t j = 0; j < pending; j++) {
            if (i == j) continue;
            const NevaBlockDescriptorV1* first = &snapshots[i];
            const NevaBlockDescriptorV1* second = &snapshots[j];
            if (first->request_id != 0
                && first->request_id == second->request_id) {
                conflict = 1;
                break;
            }
            if (first->opcode == NEVA_BLOCK_OP_FLUSH
                || second->opcode == NEVA_BLOCK_OP_FLUSH) {
                continue;
            }
            uint64_t first_end = (uint64_t)first->data_offset
                + first->data_length;
            uint64_t second_end = (uint64_t)second->data_offset
                + second->data_length;
            if (first->data_offset < second_end
                && second->data_offset < first_end) {
                conflict = 1;
                break;
            }
        }
        if (conflict) {
            snapshots[i].status = NEVA_BLOCK_STATUS_INVALID;
            snapshots[i].transferred_bytes = 0;
        } else {
            process_descriptor(device, queue, &snapshots[i]);
        }
        uint32_t index = (base + i) % ring->queue_depth;
        descriptors[index].status = snapshots[i].status;
        descriptors[index].transferred_bytes = snapshots[i].transferred_bytes;
        descriptors[index].completion_generation++;
        memory_barrier();
        ring->request_consumer++;
        ring->completion_producer++;
    }
    memory_barrier();
    return NEVA_STATUS_OK;
}

NevaStatus blockd_serve_volume_open_queue(
    BlockDevice devices[BLOCKD_DEVICE_COUNT],
    uint32_t activation,
    const NevaServiceInvocation* call,
    uint32_t* reply_handle) {
    if (!call || !reply_handle
        || call->payload_length != sizeof(NevaBlockQueueOpenV1)
        || call->handle == NEVA_INVALID_HANDLE
        || call->second_handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaBlockQueueOpenV1* open =
        (NevaBlockQueueOpenV1*)(uintptr_t)call->arg0;
    if (open->magic != NEVA_BLOCK_QUEUE_OPEN_MAGIC
        || open->version != NEVA_BLOCK_ABI_VERSION
        || open->size != sizeof(*open)
        || open->request_ring_handle == 0 || open->data_region_handle == 0
        || open->request_ring_handle == open->data_region_handle
        || open->queue_depth == 0
        || open->queue_depth > NEVA_BLOCK_QUEUE_DEPTH_MAX
        || open->maximum_request_sectors == 0
        || open->maximum_request_sectors > BLOCKD_CLIENT_SECTORS_MAX
        || (open->flags & ~NEVA_BLOCK_QUEUE_FLAGS_MASK) != 0
        || open->reserved0 != 0 || open->reserved1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    BlockVolumeSpec volume;
    if (!blockd_volume_spec(devices, call->object_id, &volume)) {
        return NEVA_STATUS_STALE;
    }
    // Each exported volume has one bounded submission queue. Reopening it is
    // the recovery boundary after a supervised client exits without CLOSE.
    // Closing here also invalidates the old queue object ID before reuse.
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        if (g_client_queues[i].active
            && g_client_queues[i].volume_id == volume.id) {
            blockd_close_client_queue(&g_client_queues[i]);
        }
    }
    BlockClientQueue* queue = NULL;
    for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
        if (!g_client_queues[i].active) {
            queue = &g_client_queues[i];
            break;
        }
    }
    if (!queue) return NEVA_STATUS_LIMIT_REACHED;
    uint32_t ring_handle = sys_handle_dup(
        call->handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    uint32_t data_handle = sys_handle_dup(
        call->second_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE);
    if (!ring_handle || !data_handle) {
        if (ring_handle) (void)sys_handle_close(ring_handle);
        if (data_handle) (void)sys_handle_close(data_handle);
        return NEVA_STATUS_NO_MEMORY;
    }
    void* ring_mapping = sys_shm_map(ring_handle);
    void* data_mapping = sys_shm_map(data_handle);
    if (!ring_mapping || ring_mapping == (void*)-1
        || !data_mapping || data_mapping == (void*)-1) {
        if (ring_mapping && ring_mapping != (void*)-1) {
            (void)sys_shm_unmap(ring_handle);
        }
        else (void)sys_handle_close(ring_handle);
        if (data_mapping && data_mapping != (void*)-1) {
            (void)sys_shm_unmap(data_handle);
        }
        else (void)sys_handle_close(data_handle);
        return NEVA_STATUS_BAD_HANDLE;
    }
    uint64_t object_id = g_next_queue_id++;
    if (object_id == 0) object_id = g_next_queue_id++;
    *queue = (BlockClientQueue){
        .active = 1,
        .ring_handle = ring_handle,
        .data_handle = data_handle,
        .generation = 1,
        .volume_generation = volume.device->reset_generation,
        .flags = open->flags,
        .queue_depth = open->queue_depth,
        .maximum_request_sectors = open->maximum_request_sectors,
        .object_id = object_id,
        .volume_id = volume.id,
        .device_index = volume.device_index,
        .owner_pid = call->caller_pid,
        .start_sector = volume.start_sector,
        .sector_count = volume.sector_count,
        .ring = (NevaBlockRingHeaderV1*)ring_mapping,
        .data = (uint8_t*)data_mapping,
    };
    memset(queue->ring, 0, 4096);
    *queue->ring = (NevaBlockRingHeaderV1){
        .magic = NEVA_BLOCK_RING_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .header_size = sizeof(NevaBlockRingHeaderV1),
        .descriptor_size = sizeof(NevaBlockDescriptorV1),
        .queue_depth = open->queue_depth,
        .queue_generation = queue->generation,
        .volume_id = volume.id,
    };
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .object_type = NEVA_OBJECT_TYPE_REMOTE_OBJECT,
        .interface_id = NEVA_BLOCK_QUEUE_INTERFACE_ID,
        .object_id = object_id,
    };
    // QUERY is method one and therefore bit zero, like all method masks.
    mint.rights = (1U << (BLOCK_QUEUE_RPC_QUERY - 1U))
        | (1U << (BLOCK_QUEUE_RPC_KICK - 1U))
        | (1U << (BLOCK_QUEUE_RPC_CLOSE - 1U));
    int64_t remote = (int64_t)sys_rpc(
        activation, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    if (remote <= 0 || remote > UINT32_MAX) {
        blockd_close_client_queue(queue);
        return NEVA_STATUS_NO_MEMORY;
    }
    *reply_handle = (uint32_t)remote;
    return NEVA_STATUS_OK;
}

