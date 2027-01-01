#include "fsd_internal.h"

static uint64_t next_req_id(FsdState* state) {
    uint64_t id = ++state->next_block_req_id;
    if (id == 0ULL) id = ++state->next_block_req_id;
    return id;
}

int fsd_block_submit_batch(FsdState* state, const FsdBlockBatchReq* reqs,
                           uint32_t count) {
    if (!state || !reqs || count == 0U) return count == 0U ? 0 : -1;
    uint32_t max_sec = state->max_request_sectors ? state->max_request_sectors : 8U;
    uint32_t depth = state->ring && state->ring->queue_depth
        ? state->ring->queue_depth : 1U;
    if (depth > NEVA_BLOCK_QUEUE_DEPTH_MAX) depth = NEVA_BLOCK_QUEUE_DEPTH_MAX;
    uint32_t region_bytes = state->data_bytes ? state->data_bytes : FSD_DATA_BYTES;

    uint32_t pos = 0U;
    while (pos < count) {
        // Pack up to `depth` non-overlapping descriptors fitting in `region_bytes`.
        uint32_t batch = 0U;
        uint32_t data_cursor = 0U;
        uint32_t offsets[NEVA_BLOCK_QUEUE_DEPTH_MAX];
        uint32_t lengths[NEVA_BLOCK_QUEUE_DEPTH_MAX];
        uint32_t slots[NEVA_BLOCK_QUEUE_DEPTH_MAX];

        while (pos + batch < count && batch < depth) {
            const FsdBlockBatchReq* r = &reqs[pos + batch];
            if (!r->bytes || r->sector_count == 0U || r->sector_count > max_sec
                || (r->opcode != NEVA_BLOCK_OP_READ
                    && r->opcode != NEVA_BLOCK_OP_WRITE)) {
                return -1;
            }
            uint32_t len = r->sector_count * 512U;
            if (len > region_bytes) return -1;
            if (batch > 0U && len > region_bytes - data_cursor) break;
            offsets[batch] = data_cursor;
            lengths[batch] = len;
            data_cursor += len;
            batch++;
        }

        int ok = 0;
        for (uint32_t attempt = 0U; attempt < 2U; attempt++) {
            uint32_t cur_depth = state->ring->queue_depth;
            if (cur_depth == 0U || cur_depth > NEVA_BLOCK_QUEUE_DEPTH_MAX) {
                return -1;
            }
            if (batch > cur_depth) batch = cur_depth;
            NevaBlockDescriptorV1* descriptors = (NevaBlockDescriptorV1*)(
                (uint8_t*)state->ring + sizeof(*state->ring));
            uint32_t prod = state->ring->request_producer;

            for (uint32_t i = 0U; i < batch; i++) {
                const FsdBlockBatchReq* r = &reqs[pos + i];
                if (r->opcode == NEVA_BLOCK_OP_WRITE
                    && r->bytes != state->data + offsets[i]) {
                    memmove(state->data + offsets[i], r->bytes, lengths[i]);
                }
                uint32_t slot = (prod + i) % cur_depth;
                slots[i] = slot;
                descriptors[slot] = (NevaBlockDescriptorV1){
                    .request_id = next_req_id(state),
                    .opcode = r->opcode,
                    .flags = r->flags,
                    .status = NEVA_BLOCK_STATUS_CANCELLED,
                    .start_sector = r->sector,
                    .sector_count = r->sector_count,
                    .data_offset = offsets[i],
                    .data_length = lengths[i],
                };
            }
            fsd_barrier();
            state->ring->request_producer = prod + batch;
            NevaServiceResult result = sys_service_call(
                state->queue, BLOCK_QUEUE_RPC_KICK, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            fsd_barrier();

            uint32_t completed = state->ring->completion_producer
                - state->ring->completion_consumer;
            if (result.status == NEVA_STATUS_OK && completed >= batch) {
                int all_good = 1;
                for (uint32_t i = 0U; i < batch; i++) {
                    const NevaBlockDescriptorV1* d = &descriptors[slots[i]];
                    if (d->status != NEVA_BLOCK_STATUS_OK
                        || d->transferred_bytes != lengths[i]) {
                        all_good = 0;
                        break;
                    }
                }
                if (all_good) {
                    for (uint32_t i = 0U; i < batch; i++) {
                        const FsdBlockBatchReq* r = &reqs[pos + i];
                        if (r->opcode == NEVA_BLOCK_OP_READ
                            && r->bytes != state->data + offsets[i]) {
                            memcpy(r->bytes, state->data + offsets[i],
                                   lengths[i]);
                        }
                    }
                    state->ring->completion_consumer += batch;
                    ok = 1;
                    break;
                }
            }

            uint32_t fail_slot = slots[0];
            neva_print("D4_BLOCK_READ: status="); neva_print_int(result.status);
            neva_print(" descriptor="); neva_print_int(descriptors[fail_slot].status);
            neva_print(" bytes="); neva_print_int(descriptors[fail_slot].transferred_bytes);
            neva_print(" expected="); neva_print_int(lengths[0]);
            neva_print(" sector="); neva_print_int(reqs[pos].sector);
            neva_print(" volume="); neva_print_int(state->volume_id); neva_putc('\n');
            if (attempt != 0U
                || (result.status != NEVA_STATUS_STALE
                    && result.status != NEVA_STATUS_PEER_RESTARTED
                    && result.status != NEVA_STATUS_PEER_CLOSED)) {
                return -1;
            }
            if (fsd_open_block_queue(state) < 0) return -1;
            // Re-check effective region size after queue reopen.
            region_bytes = state->data_bytes ? state->data_bytes : FSD_DATA_BYTES;
            if (data_cursor > region_bytes) {
                batch = 1U;
                data_cursor = lengths[0];
                if (data_cursor > region_bytes) return -1;
            }
        }
        if (!ok) return -1;
        pos += batch;
    }
    return 0;
}

int fsd_block_transfer(FsdState* state, uint8_t opcode, uint64_t sector,
                       uint32_t sector_count, uint8_t* bytes,
                       uint8_t flags) {
    FsdBlockBatchReq req = {
        .opcode = opcode,
        .flags = flags,
        .sector = sector,
        .sector_count = sector_count,
        .bytes = bytes,
    };
    return fsd_block_submit_batch(state, &req, 1U);
}

int fsd_block_submit(FsdState* state, uint64_t sector,
                     uint32_t sector_count, uint8_t* output) {
    return fsd_block_transfer(
        state, NEVA_BLOCK_OP_READ, sector, sector_count, output, 0);
}

int fsd_block_write(FsdState* state, uint64_t sector,
                    uint32_t sector_count, uint8_t* input) {
    return fsd_block_transfer(state, NEVA_BLOCK_OP_WRITE, sector, sector_count,
                              input, NEVA_BLOCK_REQUEST_FLAG_FUA);
}

int fsd_block_write_nofua(FsdState* state, uint64_t sector,
                          uint32_t sector_count, uint8_t* input) {
    return fsd_block_transfer(state, NEVA_BLOCK_OP_WRITE, sector, sector_count,
                              input, 0);
}

int fsd_block_extent_flags(FsdState* state, uint8_t opcode, uint64_t sector,
                           uint32_t sector_count, uint8_t* bytes,
                           uint8_t flags) {
    if (!state || !bytes) return -1;
    if (sector_count == 0U) return 0;
    uint32_t max_sec = state->max_request_sectors
        ? state->max_request_sectors : 8U;
    uint32_t transferred = 0U;
    while (transferred < sector_count) {
        FsdBlockBatchReq batch[FSD_QUEUE_DEPTH];
        uint32_t n = 0U;
        while (transferred < sector_count && n < FSD_QUEUE_DEPTH) {
            uint32_t chunk = sector_count - transferred;
            if (chunk > max_sec) chunk = max_sec;
            batch[n++] = (FsdBlockBatchReq){
                .opcode = opcode,
                .flags = opcode == NEVA_BLOCK_OP_WRITE ? flags : 0U,
                .sector = sector + transferred,
                .sector_count = chunk,
                .bytes = bytes + (size_t)transferred * 512U,
            };
            transferred += chunk;
        }
        if (fsd_block_submit_batch(state, batch, n) < 0) return -1;
    }
    return 0;
}

int fsd_block_extent(FsdState* state, uint8_t opcode, uint64_t sector,
                     uint32_t sector_count, uint8_t* bytes) {
    uint8_t flags = opcode == NEVA_BLOCK_OP_WRITE
        ? NEVA_BLOCK_REQUEST_FLAG_FUA : 0U;
    return fsd_block_extent_flags(state, opcode, sector, sector_count,
                                  bytes, flags);
}

int fsd_open_block_queue(FsdState* state) {
    NevaRemoteObjectInfoV2 remote;
    NevaBlockVolumeInfoV1 volume;
    if ((NevaStatus)(int64_t)sys_rpc(
            state->volume, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_BLOCK_VOLUME_INTERFACE_ID
        || sys_service_call(
               state->volume, BLOCK_VOLUME_RPC_QUERY,
               (uint64_t)(uintptr_t)&volume, 0, 0, sizeof(volume),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || volume.magic != NEVA_BLOCK_VOLUME_MAGIC
        || volume.volume_id != remote.object_id) {
        return -1;
    }
    state->volume_id = volume.volume_id;
    state->sector_count = volume.sector_count;
    state->volume_generation = volume.generation;
    uint32_t max_sec = volume.maximum_request_sectors;
    if (max_sec == 0U) max_sec = 8U;
    if (max_sec > FSD_MAX_REQUEST_SECTORS) max_sec = FSD_MAX_REQUEST_SECTORS;
    uint32_t qdepth = FSD_QUEUE_DEPTH;
    if (volume.maximum_queue_depth != 0U && volume.maximum_queue_depth < qdepth) {
        qdepth = volume.maximum_queue_depth;
    }
    if (qdepth == 0U) qdepth = 1U;
    // Allocate a multi-slot data SHM up to NEVA_BLOCK_DATA_REGION_MAX (256 KiB)
    // so batched descriptors run in parallel when block_port honors full SHM size.
    uint32_t min_bytes = ((max_sec * 512U) + 4095U) & ~4095U;
    if (min_bytes < FSD_DATA_BYTES) min_bytes = FSD_DATA_BYTES;
    uint32_t alloc_bytes = FSD_DATA_BYTES_MAX;
    if (alloc_bytes < min_bytes) alloc_bytes = min_bytes;
    state->max_request_sectors = max_sec;
    state->queue_depth = qdepth;
    if (state->queue) {
        (void)sys_handle_close(state->queue);
        state->queue = 0;
    }
    if (!state->ring_handle) {
        state->ring_handle = sys_shm_create(FSD_DATA_BYTES);
        state->data_handle = sys_shm_create(alloc_bytes);
        if (!state->data_handle && alloc_bytes > min_bytes) {
            alloc_bytes = min_bytes;
            state->data_handle = sys_shm_create(alloc_bytes);
        }
        state->data_alloc_bytes = alloc_bytes;
        state->ring = (NevaBlockRingHeaderV1*)sys_shm_map(
            state->ring_handle);
        state->data = (uint8_t*)sys_shm_map(state->data_handle);
    } else {
        alloc_bytes = state->data_alloc_bytes;
    }
    if (!state->ring_handle || !state->data_handle
        || !state->ring || state->ring == (void*)-1
        || !state->data || state->data == (void*)-1) {
        return -1;
    }
    uint32_t ring_transfer = sys_handle_dup(
        state->ring_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                                | HANDLE_RIGHT_TRANSFER);
    uint32_t data_transfer = sys_handle_dup(
        state->data_handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                                | HANDLE_RIGHT_TRANSFER);
    if (!ring_transfer || !data_transfer) {
        if (ring_transfer) (void)sys_handle_close(ring_transfer);
        if (data_transfer) (void)sys_handle_close(data_transfer);
        return -1;
    }
    NevaBlockQueueOpenV1 open = {
        .magic = NEVA_BLOCK_QUEUE_OPEN_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(open),
        .request_ring_handle = ring_transfer,
        .data_region_handle = data_transfer,
        .queue_depth = (uint16_t)qdepth,
        .maximum_request_sectors = max_sec,
        .flags = state->kind == FSD_NEVFS ? 0
                                          : NEVA_BLOCK_QUEUE_FLAG_READ_ONLY,
    };
    NevaServiceResult opened = sys_service_call_pair(
        state->volume, BLOCK_VOLUME_RPC_OPEN_QUEUE,
        (uint64_t)(uintptr_t)&open, 0, ring_transfer, data_transfer,
        sizeof(open), NEVA_DEADLINE_INFINITE);
    // Successful admission moved both duplicates; failed admission leaves
    // them local. Closing is therefore either cleanup or a harmless stale close.
    (void)sys_handle_close(ring_transfer);
    (void)sys_handle_close(data_transfer);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;
    state->queue = opened.handle;

    // Discover the actual data window accepted by block_port (handles both
    // 64 KiB legacy clamp and 256 KiB Perf Wave 1 SHM sizing seamlessly).
    uint32_t effective_bytes = min_bytes;
    NevaBlockQueueInfoV1 qinfo = { 0 };
    if (sys_service_call(
            state->queue, BLOCK_QUEUE_RPC_QUERY,
            (uint64_t)(uintptr_t)&qinfo, 0, 0, sizeof(qinfo),
            NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK
        && qinfo.magic == NEVA_BLOCK_QUEUE_INFO_MAGIC
        && qinfo.charged_bytes > FSD_DATA_BYTES) {
        uint64_t qdata = qinfo.charged_bytes - FSD_DATA_BYTES;
        if (qdata > alloc_bytes) qdata = alloc_bytes;
        if (qdata >= min_bytes) effective_bytes = (uint32_t)qdata;
    }
    state->data_bytes = effective_bytes;
    fsd_nevfs_cache_on_reconnect(state);
    return 0;
}
