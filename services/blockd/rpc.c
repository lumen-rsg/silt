#include "blockd_internal.h"

int blockd_volume_spec(BlockDevice devices[BLOCKD_DEVICE_COUNT],
                       uint64_t volume_id,
                       BlockVolumeSpec* output) {
    if (!devices || !output) return 0;
    BlockVolumeSpec spec = { .id = volume_id };
    if (volume_id == BLOCKD_VOLUME_ID) {
        spec.device_index = BLOCKD_SCRATCH_DEVICE_INDEX;
    } else if (volume_id == BLOCKD_FAT_VOLUME_ID) {
        spec.device_index = BLOCKD_FAT_DEVICE_INDEX;
    } else if (volume_id == BLOCKD_EXT4_VOLUME_ID) {
        spec.device_index = BLOCKD_EXT4_DEVICE_INDEX;
    } else if (volume_id == BLOCKD_NEVFS_VOLUME_ID) {
        spec.device_index = BLOCKD_NEVFS_DEVICE_INDEX;
    } else {
        return 0;
    }
    spec.device = &devices[spec.device_index];
    spec.sector_count = spec.device->sector_count;
    if (spec.sector_count == 0) return 0;
    *output = spec;
    return 1;
}


NevaStatus blockd_serve_block_call(
    BlockDevice devices[BLOCKD_DEVICE_COUNT],
    uint32_t activation,
    const NevaServiceInvocation* call,
    uint32_t* reply_handle) {
    if (!call || !devices || !reply_handle) return NEVA_STATUS_INVALID_ARGUMENT;
    if (call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->interface_id == NEVA_BLOCK_VOLUME_INTERFACE_ID) {
        BlockVolumeSpec volume;
        if (!blockd_volume_spec(devices, call->object_id, &volume)) {
            return NEVA_STATUS_STALE;
        }
        if (call->method == BLOCK_VOLUME_RPC_QUERY
            && call->payload_length == sizeof(NevaBlockVolumeInfoV1)) {
            NevaBlockVolumeInfoV1* info =
                (NevaBlockVolumeInfoV1*)(uintptr_t)call->arg0;
            *info = (NevaBlockVolumeInfoV1){
                .magic = NEVA_BLOCK_VOLUME_MAGIC,
                .version = NEVA_BLOCK_ABI_VERSION,
                .size = sizeof(*info),
                .volume_id = volume.id,
                .generation = volume.device->reset_generation,
                .flags = NEVA_BLOCK_VOLUME_FLAG_READ
                    | NEVA_BLOCK_VOLUME_FLAG_WRITE
                    | NEVA_BLOCK_VOLUME_FLAG_FLUSH,
                .logical_block_size = 512,
                .physical_block_size = 512,
                .sector_count = volume.sector_count,
                .maximum_request_sectors = BLOCKD_CLIENT_SECTORS_MAX,
                .maximum_queue_depth = NEVA_BLOCK_QUEUE_DEPTH_MAX,
            };
            return NEVA_STATUS_OK;
        }
        if (call->method == BLOCK_VOLUME_RPC_OPEN_QUEUE) {
            return blockd_serve_volume_open_queue(
                devices, activation, call, reply_handle);
        }
        if (call->method == BLOCK_VOLUME_RPC_FLUSH
            && call->payload_length == sizeof(NevaBlockFlushV1)) {
            NevaBlockFlushV1* flush =
                (NevaBlockFlushV1*)(uintptr_t)call->arg0;
            if (flush->magic != NEVA_BLOCK_FLUSH_MAGIC
                || flush->version != NEVA_BLOCK_ABI_VERSION
                || flush->size != sizeof(*flush)
                || flush->expected_volume_generation
                       != volume.device->reset_generation
                || flush->flags != 0 || flush->reserved != 0) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            if (volume.id == BLOCKD_VOLUME_ID
                && g_scratch_flush_calls++ == 0) {
                neva_println("B4_RESET_ACTIVE_IO: admitted");
                sys_sleep(100);
            }
            return volume.device->flush_supported
                && blockd_submit(volume.device, VIRTIO_BLK_T_FLUSH, 0, NULL) == 0
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        if (call->method == BLOCK_VOLUME_RPC_QUEUE_STATS
            && call->payload_length == sizeof(NevaBlockQueueStatsV1)) {
            blockd_reclaim_dead_callers(volume.device->system_handle);
            NevaBlockQueueStatsV1* stats =
                (NevaBlockQueueStatsV1*)(uintptr_t)call->arg0;
            *stats = (NevaBlockQueueStatsV1){
                .magic = NEVA_BLOCK_QUEUE_STATS_MAGIC,
                .version = NEVA_BLOCK_ABI_VERSION,
                .size = sizeof(*stats),
                .volume_id = volume.id,
                .volume_generation = volume.device->reset_generation,
                .reclaimed_queues = g_reclaimed_queues,
            };
            for (uint32_t i = 0; i < BLOCKD_CLIENT_QUEUE_MAX; i++) {
                const BlockClientQueue* queue = &g_client_queues[i];
                if (!queue->active || queue->volume_id != volume.id) continue;
                stats->active_queues++;
                stats->charged_bytes += 8192;
                stats->inflight_requests += (uint16_t)(
                    queue->ring->request_producer
                    - queue->ring->completion_consumer);
            }
            return NEVA_STATUS_OK;
        }
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->interface_id != NEVA_BLOCK_QUEUE_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    BlockClientQueue* queue = blockd_find_client_queue(call->object_id);
    if (!queue) return NEVA_STATUS_STALE;
    if (queue->volume_generation
        != devices[queue->device_index].reset_generation) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == BLOCK_QUEUE_RPC_QUERY
        && call->payload_length == sizeof(NevaBlockQueueInfoV1)) {
        NevaBlockQueueInfoV1* info =
            (NevaBlockQueueInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaBlockQueueInfoV1){
            .magic = NEVA_BLOCK_QUEUE_INFO_MAGIC,
            .version = NEVA_BLOCK_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = queue->volume_id,
            .volume_generation = queue->volume_generation,
            .queue_generation = queue->generation,
            .queue_depth = queue->ring->queue_depth,
            .inflight_requests = (uint16_t)(queue->ring->request_producer
                - queue->ring->completion_consumer),
            .maximum_request_sectors = queue->maximum_request_sectors,
            .flags = queue->flags,
            .charged_bytes = 8192,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == BLOCK_QUEUE_RPC_KICK && call->payload_length == 0) {
        return blockd_kick_client_queue(&devices[queue->device_index], queue);
    }
    if (call->method == BLOCK_QUEUE_RPC_CLOSE && call->payload_length == 0) {
        blockd_close_client_queue(queue);
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

