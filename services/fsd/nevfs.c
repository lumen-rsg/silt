#include "fsd_internal.h"

static int nevfs_io_read_block(void* ctx, uint32_t block,
                               uint8_t out[NEVFS_BLOCK_SIZE]) {
    FsdState* state = ctx;
    return fsd_block_submit(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                            NEVFS_SECTORS_PER_BLOCK, out);
}

static int nevfs_io_write_block(void* ctx, uint32_t block,
                                const uint8_t in[NEVFS_BLOCK_SIZE]) {
    FsdState* state = ctx;
    return fsd_block_write(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                           NEVFS_SECTORS_PER_BLOCK, (uint8_t*)(uintptr_t)in);
}

static int nevfs_io_flush(void* ctx) {
    return fsd_journal_flush((FsdState*)ctx);
}

static uint64_t nevfs_io_now_sec(void* ctx) {
    FsdState* state = ctx;
    if (!state || !state->system) return 0;
    uint64_t ns = sys_rpc(state->system, SYSTEM_RPC_REALTIME_NS, 0, 0);
    if ((int64_t)ns <= 0) return 0;
    return ns / 1000000000ULL;
}

NevaStatus fsd_nevfs_status(int rc) {
    switch (rc) {
        case NEVFS_OK: return NEVA_STATUS_OK;
        case NEVFS_ERR_NOENT: return NEVA_STATUS_NOT_FOUND;
        case NEVFS_ERR_EXIST: return NEVA_STATUS_ALREADY_EXISTS;
        case NEVFS_ERR_NOSPC: return NEVA_STATUS_QUOTA_EXCEEDED;
        case NEVFS_ERR_BUSY: return NEVA_STATUS_BUSY;
        case NEVFS_ERR_STALE: return NEVA_STATUS_STALE;
        case NEVFS_ERR_BAD_STATE: return NEVA_STATUS_BAD_STATE;
        case NEVFS_ERR_ISDIR:
        case NEVFS_ERR_NOTDIR:
        case NEVFS_ERR_INVAL: return NEVA_STATUS_INVALID_ARGUMENT;
        default: return NEVA_STATUS_IO;
    }
}

uint64_t fsd_nevfs_object_id(uint64_t tag, uint32_t ino, uint32_t gen) {
    return tag | (((uint64_t)gen & 0xFFFFFFFFULL) << 24)
        | ((uint64_t)ino & 0xFFFFFFULL);
}

int fsd_nevfs_decode_id(uint64_t object_id, uint64_t expected_tag,
                        uint32_t* ino_out, uint32_t* gen_out) {
    if ((object_id & FSD_NEVFS_TAG_MASK) != expected_tag) return -1;
    uint32_t ino = (uint32_t)(object_id & 0xFFFFFFULL);
    uint32_t gen = (uint32_t)((object_id >> 24) & 0xFFFFFFFFULL);
    if (ino < NEVFS_ROOT_INO || gen == 0) return -1;
    if (ino_out) *ino_out = ino;
    if (gen_out) *gen_out = gen;
    return 0;
}

int fsd_parse_nevfs(FsdState* state) {
    NevfsIo io = {
        .ctx = state,
        .read_block = nevfs_io_read_block,
        .write_block = nevfs_io_write_block,
        .flush = nevfs_io_flush,
        .now_sec = nevfs_io_now_sec,
    };
    if (nevfs_mount(&state->nevfs, io, state->sector_count) != NEVFS_OK) {
        return -1;
    }
    state->nevfs_native = 1;
    return 0;
}

int fsd_init_nevfs_nodes(FsdState* state) {
    (void)state;
    return 0;
}
