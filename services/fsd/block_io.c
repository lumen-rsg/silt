#include "fsd_internal.h"

int fsd_open_block_queue(FsdState* state);

int fsd_block_transfer(FsdState* state, uint8_t opcode, uint64_t sector,
                          uint32_t sector_count, uint8_t* bytes,
                          uint8_t flags) {
    uint32_t max_sec = state ? (state->max_request_sectors ? state->max_request_sectors : 8U) : 0U;
    if (!state || !bytes || sector_count == 0 || sector_count > max_sec
        || (opcode != NEVA_BLOCK_OP_READ && opcode != NEVA_BLOCK_OP_WRITE)) {
        return -1;
    }
    uint32_t length = sector_count * 512U;
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        if (opcode == NEVA_BLOCK_OP_WRITE) memcpy(state->data, bytes, length);
        NevaBlockDescriptorV1* descriptors = (NevaBlockDescriptorV1*)(
            (uint8_t*)state->ring + sizeof(*state->ring));
        uint32_t index = state->ring->request_producer
            % state->ring->queue_depth;
        descriptors[index] = (NevaBlockDescriptorV1){
            .request_id = state->ring->request_producer + 1U,
            .opcode = opcode,
            .flags = flags,
            .status = NEVA_BLOCK_STATUS_CANCELLED,
            .start_sector = sector,
            .sector_count = sector_count,
            .data_length = sector_count * 512U,
        };
        fsd_barrier();
        state->ring->request_producer++;
        NevaServiceResult result = sys_service_call(
            state->queue, BLOCK_QUEUE_RPC_KICK, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        fsd_barrier();
        if (result.status == NEVA_STATUS_OK
            && state->ring->completion_producer
                   != state->ring->completion_consumer
            && descriptors[index].status == NEVA_BLOCK_STATUS_OK
            && descriptors[index].transferred_bytes == length) {
            if (opcode == NEVA_BLOCK_OP_READ && bytes != state->data) {
                memcpy(bytes, state->data, length);
            }
            state->ring->completion_consumer++;
            return 0;
        }
        neva_print("D4_BLOCK_READ: status="); neva_print_int(result.status);
        neva_print(" descriptor="); neva_print_int(descriptors[index].status);
        neva_print(" bytes="); neva_print_int(descriptors[index].transferred_bytes);
        neva_print(" expected="); neva_print_int(length);
        neva_print(" sector="); neva_print_int(sector);
        neva_print(" volume="); neva_print_int(state->volume_id); neva_putc('\n');
        if (attempt != 0
            || (result.status != NEVA_STATUS_STALE
                && result.status != NEVA_STATUS_PEER_RESTARTED
                && result.status != NEVA_STATUS_PEER_CLOSED)) {
            return -1;
        }
        if (fsd_open_block_queue(state) < 0) return -1;
    }
    return -1;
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

int fsd_block_extent(FsdState* state, uint8_t opcode, uint64_t sector,
                        uint32_t sector_count, uint8_t* bytes) {
    uint32_t max_sec = state && state->max_request_sectors
        ? state->max_request_sectors : 8U;
    uint32_t transferred = 0;
    while (transferred < sector_count) {
        uint32_t chunk = sector_count - transferred;
        if (chunk > max_sec) chunk = max_sec;
        int result = opcode == NEVA_BLOCK_OP_WRITE
            ? fsd_block_write(
                  state, sector + transferred, chunk,
                  bytes + transferred * 512U)
            : fsd_block_submit(
                  state, sector + transferred, chunk,
                  bytes + transferred * 512U);
        if (result < 0) return -1;
        transferred += chunk;
    }
    return 0;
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
    if (max_sec == 0) max_sec = 8U;
    if (max_sec > FSD_MAX_REQUEST_SECTORS) max_sec = FSD_MAX_REQUEST_SECTORS;
    uint32_t data_bytes = ((max_sec * 512U) + 4095U) & ~4095U;
    if (data_bytes < FSD_DATA_BYTES) data_bytes = FSD_DATA_BYTES;
    if (data_bytes > FSD_DATA_BYTES_MAX) data_bytes = FSD_DATA_BYTES_MAX;
    state->max_request_sectors = max_sec;
    state->data_bytes = data_bytes;
    if (state->queue) {
        (void)sys_handle_close(state->queue);
        state->queue = 0;
    }
    if (!state->ring_handle) {
        state->ring_handle = sys_shm_create(FSD_DATA_BYTES);
        state->data_handle = sys_shm_create(data_bytes);
        state->ring = (NevaBlockRingHeaderV1*)sys_shm_map(
            state->ring_handle);
        state->data = (uint8_t*)sys_shm_map(state->data_handle);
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
        .queue_depth = FSD_QUEUE_DEPTH,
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
    fsd_nevfs_cache_reset();
    return 0;
}

