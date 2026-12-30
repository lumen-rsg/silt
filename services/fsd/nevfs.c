#include "fsd_internal.h"

#include <string.h>

#define FSD_NEVFS_CACHE_SETS 512U
#define FSD_NEVFS_CACHE_WAYS 4U
#define FSD_NEVFS_READAHEAD_BLOCKS 16U

typedef struct {
    uint64_t lru_tick;
    uint32_t block;
    uint8_t valid;
    uint8_t data[NEVFS_BLOCK_SIZE];
} FsdNevfsCacheEntry;

static FsdNevfsCacheEntry g_nevfs_cache[FSD_NEVFS_CACHE_SETS][FSD_NEVFS_CACHE_WAYS];
static uint64_t g_nevfs_cache_tick;
static uint8_t g_nevfs_ra_buf[FSD_NEVFS_READAHEAD_BLOCKS * NEVFS_BLOCK_SIZE];

static int nevfs_is_journal_block(const FsdState* state, uint32_t block) {
    return state && state->nevfs.journal_enabled
        && block >= state->nevfs.journal_start
        && block <= state->nevfs.journal_start + NEVFS_TX_MAX_BLOCKS;
}

void fsd_nevfs_cache_reset(void) {
    for (uint32_t s = 0; s < FSD_NEVFS_CACHE_SETS; s++) {
        for (uint32_t w = 0; w < FSD_NEVFS_CACHE_WAYS; w++) {
            g_nevfs_cache[s][w].valid = 0;
            g_nevfs_cache[s][w].lru_tick = 0;
        }
    }
    g_nevfs_cache_tick = 0;
}

static int cache_lookup(uint32_t block, uint8_t out[NEVFS_BLOCK_SIZE]) {
    uint32_t set = block & (FSD_NEVFS_CACHE_SETS - 1U);
    for (uint32_t w = 0; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_nevfs_cache[set][w].valid && g_nevfs_cache[set][w].block == block) {
            memcpy(out, g_nevfs_cache[set][w].data, NEVFS_BLOCK_SIZE);
            g_nevfs_cache[set][w].lru_tick = ++g_nevfs_cache_tick;
            return 1;
        }
    }
    return 0;
}

static void cache_put(uint32_t block, const uint8_t in[NEVFS_BLOCK_SIZE]) {
    uint32_t set = block & (FSD_NEVFS_CACHE_SETS - 1U);
    uint32_t victim = 0;
    uint64_t oldest_tick = UINT64_MAX;
    for (uint32_t w = 0; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_nevfs_cache[set][w].valid && g_nevfs_cache[set][w].block == block) {
            memcpy(g_nevfs_cache[set][w].data, in, NEVFS_BLOCK_SIZE);
            g_nevfs_cache[set][w].lru_tick = ++g_nevfs_cache_tick;
            return;
        }
        if (!g_nevfs_cache[set][w].valid) {
            victim = w;
            oldest_tick = 0;
        } else if (g_nevfs_cache[set][w].lru_tick < oldest_tick) {
            oldest_tick = g_nevfs_cache[set][w].lru_tick;
            victim = w;
        }
    }
    g_nevfs_cache[set][victim].block = block;
    g_nevfs_cache[set][victim].valid = 1;
    memcpy(g_nevfs_cache[set][victim].data, in, NEVFS_BLOCK_SIZE);
    g_nevfs_cache[set][victim].lru_tick = ++g_nevfs_cache_tick;
}

static void cache_update_if_present(uint32_t block,
                                    const uint8_t in[NEVFS_BLOCK_SIZE]) {
    uint32_t set = block & (FSD_NEVFS_CACHE_SETS - 1U);
    for (uint32_t w = 0; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_nevfs_cache[set][w].valid && g_nevfs_cache[set][w].block == block) {
            memcpy(g_nevfs_cache[set][w].data, in, NEVFS_BLOCK_SIZE);
            return;
        }
    }
}

static void cache_invalidate(uint32_t block) {
    uint32_t set = block & (FSD_NEVFS_CACHE_SETS - 1U);
    for (uint32_t w = 0; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_nevfs_cache[set][w].valid && g_nevfs_cache[set][w].block == block) {
            g_nevfs_cache[set][w].valid = 0;
        }
    }
}

static int nevfs_io_read_block(void* ctx, uint32_t block,
                               uint8_t out[NEVFS_BLOCK_SIZE]) {
    FsdState* state = ctx;
    if (cache_lookup(block, out)) return 0;
    if (state && !nevfs_is_journal_block(state, block)) {
        uint32_t max_blocks = (state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
            ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;
        if (state->data_bytes >= NEVFS_BLOCK_SIZE) {
            uint32_t data_blocks = state->data_bytes / NEVFS_BLOCK_SIZE;
            if (data_blocks < max_blocks) max_blocks = data_blocks;
        }
        uint64_t total_blocks = state->sector_count / NEVFS_SECTORS_PER_BLOCK;
        if ((uint64_t)block < total_blocks && max_blocks > 1U) {
            uint32_t ra = FSD_NEVFS_READAHEAD_BLOCKS;
            uint64_t rem = total_blocks - (uint64_t)block;
            if (rem < ra) ra = (uint32_t)rem;
            if (max_blocks < ra) ra = max_blocks;
            for (uint32_t i = 1U; i < ra; i++) {
                if (nevfs_is_journal_block(state, block + i)) {
                    ra = i;
                    break;
                }
            }
            if (ra > 1U
                && fsd_block_submit(state,
                                    (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                                    ra * NEVFS_SECTORS_PER_BLOCK,
                                    g_nevfs_ra_buf) >= 0) {
                memcpy(out, g_nevfs_ra_buf, NEVFS_BLOCK_SIZE);
                for (uint32_t i = ra; i > 0U; i--) {
                    uint32_t idx = i - 1U;
                    cache_put(block + idx,
                              g_nevfs_ra_buf + (size_t)idx * NEVFS_BLOCK_SIZE);
                }
                return 0;
            }
        }
    }
    if (fsd_block_submit(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                         NEVFS_SECTORS_PER_BLOCK, out) < 0) {
        return -1;
    }
    if (!nevfs_is_journal_block(state, block)) {
        cache_put(block, out);
    }
    return 0;
}

static int nevfs_io_write_block(void* ctx, uint32_t block,
                                const uint8_t in[NEVFS_BLOCK_SIZE]) {
    FsdState* state = ctx;
    if (fsd_block_write_nofua(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                              NEVFS_SECTORS_PER_BLOCK,
                              (uint8_t*)(uintptr_t)in) < 0) {
        cache_invalidate(block);
        return -1;
    }
    if (!nevfs_is_journal_block(state, block)) {
        cache_put(block, in);
    } else {
        cache_update_if_present(block, in);
    }
    return 0;
}

static int nevfs_io_read_blocks(void* ctx, uint32_t start_block,
                                uint32_t count, uint8_t* out) {
    if (count == 1U) {
        return nevfs_io_read_block(ctx, start_block, out);
    }
    FsdState* state = ctx;
    uint32_t cached = 0;
    while (cached < count) {
        if (!cache_lookup(start_block + cached,
                          out + (size_t)cached * NEVFS_BLOCK_SIZE)) {
            break;
        }
        cached++;
    }
    if (cached == count) return 0;

    uint32_t max_blocks = (state && state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
        ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;
    uint32_t done = cached;
    while (done < count) {
        if ((count - done) == 1U) {
            return nevfs_io_read_block(
                ctx, start_block + done, out + (size_t)done * NEVFS_BLOCK_SIZE);
        }
        uint32_t chunk = count - done;
        if (chunk > max_blocks) chunk = max_blocks;
        if (fsd_block_submit(state,
                             (uint64_t)(start_block + done) * NEVFS_SECTORS_PER_BLOCK,
                             chunk * NEVFS_SECTORS_PER_BLOCK,
                             out + (size_t)done * NEVFS_BLOCK_SIZE) < 0) {
            return -1;
        }
        for (uint32_t i = 0; i < chunk; i++) {
            uint32_t blk = start_block + done + i;
            const uint8_t* src = out + (size_t)(done + i) * NEVFS_BLOCK_SIZE;
            if (count <= 16U && !nevfs_is_journal_block(state, blk)) {
                cache_put(blk, src);
            } else {
                cache_update_if_present(blk, src);
            }
        }
        done += chunk;
    }
    return 0;
}

static int nevfs_io_write_blocks(void* ctx, uint32_t start_block,
                                 uint32_t count, const uint8_t* in) {
    FsdState* state = ctx;
    uint32_t max_blocks = (state && state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
        ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;
    uint32_t done = 0;
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > max_blocks) chunk = max_blocks;
        if (fsd_block_write_nofua(
                state, (uint64_t)(start_block + done) * NEVFS_SECTORS_PER_BLOCK,
                chunk * NEVFS_SECTORS_PER_BLOCK,
                (uint8_t*)(uintptr_t)(in + (size_t)done * NEVFS_BLOCK_SIZE)) < 0) {
            for (uint32_t b = 0; b < count; b++) {
                cache_invalidate(start_block + b);
            }
            return -1;
        }
        done += chunk;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t blk = start_block + i;
        const uint8_t* src = in + (size_t)i * NEVFS_BLOCK_SIZE;
        if (count <= 16U && !nevfs_is_journal_block(state, blk)) {
            cache_put(blk, src);
        } else {
            cache_update_if_present(blk, src);
        }
    }
    return 0;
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

uint64_t fsd_nevfs_dir_object_id(uint32_t ino, uint32_t gen, uint64_t caps) {
    return FSD_NEVFS_DIR_TAG | (caps & FSD_NEVFS_CAP_MASK)
        | (((uint64_t)gen & 0xFFFFFFFFULL) << 24)
        | ((uint64_t)ino & 0xFFFFFFULL);
}

int fsd_nevfs_decode_id_caps(uint64_t object_id, uint64_t expected_tag,
                             uint32_t* ino_out, uint32_t* gen_out,
                             uint64_t* caps_out) {
    if ((object_id & FSD_NEVFS_TAG_MASK) != expected_tag) return -1;
    uint64_t caps = object_id & FSD_NEVFS_CAP_MASK;
    if (expected_tag != FSD_NEVFS_DIR_TAG && caps != 0) return -1;
    uint32_t ino = (uint32_t)(object_id & 0xFFFFFFULL);
    uint32_t gen = (uint32_t)((object_id >> 24) & 0xFFFFFFFFULL);
    if (ino < NEVFS_ROOT_INO || gen == 0) return -1;
    if (ino_out) *ino_out = ino;
    if (gen_out) *gen_out = gen;
    if (caps_out) *caps_out = caps;
    return 0;
}

int fsd_nevfs_decode_id(uint64_t object_id, uint64_t expected_tag,
                        uint32_t* ino_out, uint32_t* gen_out) {
    return fsd_nevfs_decode_id_caps(object_id, expected_tag,
                                    ino_out, gen_out, NULL);
}

int fsd_parse_nevfs(FsdState* state) {
    fsd_nevfs_cache_reset();
    NevfsIo io = {
        .ctx = state,
        .read_block = nevfs_io_read_block,
        .write_block = nevfs_io_write_block,
        .flush = nevfs_io_flush,
        .now_sec = nevfs_io_now_sec,
        .read_blocks = nevfs_io_read_blocks,
        .write_blocks = nevfs_io_write_blocks,
    };
    if (nevfs_mount(&state->nevfs, io, state->sector_count) != NEVFS_OK) {
        return -1;
    }
    nevfs_set_deferred_flush(&state->nevfs, 1);
    state->nevfs_native = 1;
    return 0;
}

int fsd_init_nevfs_nodes(FsdState* state) {
    (void)state;
    return 0;
}
