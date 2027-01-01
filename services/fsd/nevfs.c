#include "fsd_internal.h"

#include <string.h>

#define FSD_NEVFS_CACHE_SETS 512U
#define FSD_NEVFS_CACHE_WAYS 4U
#define FSD_NEVFS_READAHEAD_MAX 16U
#define FSD_WB_DIRTY_HIGH_WATER 128U
#define FSD_WB_FLUSH_BATCH_CAP 256U

typedef struct {
    uint64_t lru_tick;
    uint32_t block;
    uint32_t gen;
    uint8_t dirty;
    uint8_t pad[7];
} FsdCacheMeta;

typedef struct {
    uint32_t block;
    uint16_t set;
    uint16_t way;
} FsdDirtyRef;

// Split compact metadata from 4 KiB payloads so 4-way tag lookups stay in one
// cacheline and unused .bss payload pages are never faulted into RAM at boot.
static FsdCacheMeta g_cache_meta[FSD_NEVFS_CACHE_SETS][FSD_NEVFS_CACHE_WAYS];
static uint8_t g_cache_data[FSD_NEVFS_CACHE_SETS][FSD_NEVFS_CACHE_WAYS][NEVFS_BLOCK_SIZE];
static uint32_t g_cache_gen = 1U;
static uint64_t g_cache_tick;
static uint32_t g_cache_dirty_count;
static uint32_t g_ra_last_block;
static uint8_t g_ra_streak;
static uint8_t g_ra_valid;

// Multiplicative/XOR fold eliminates power-of-2 NEVFS_BLOCKS_PER_GROUP (8192)
// stride aliasing across all 512 cache sets.
static inline uint32_t cache_set_index(uint32_t block) {
    uint32_t h = block ^ (block >> 9) ^ (block >> 18);
    h *= 2654435761U;
    return (h >> 23) & (FSD_NEVFS_CACHE_SETS - 1U);
}

static int nevfs_is_journal_block(const FsdState* state, uint32_t block) {
    return state && state->kind == FSD_NEVFS && state->nevfs.journal_enabled
        && block >= state->nevfs.journal_start
        && block <= state->nevfs.journal_start + NEVFS_TX_MAX_BLOCKS;
}

void fsd_nevfs_cache_reset(void) {
    uint32_t dropped = __atomic_load_n(&g_cache_dirty_count, __ATOMIC_ACQUIRE);
    if (dropped > 0U) {
        neva_log_u64(NEVA_LOG_WARN,
                     "FSD_BCACHE: reset discarding dirty blocks=", dropped);
    }
    // O(1) generation-stamped invalidation avoids dirty-faulting 8 MiB .bss.
    g_cache_gen++;
    if (g_cache_gen == 0U) {
        memset(g_cache_meta, 0, sizeof(g_cache_meta));
        g_cache_gen = 1U;
    }
    g_cache_tick = 0ULL;
    __atomic_store_n(&g_cache_dirty_count, 0U, __ATOMIC_RELEASE);
    g_ra_valid = 0U;
    g_ra_streak = 0U;
}

void fsd_nevfs_cache_on_reconnect(FsdState* state) {
    uint32_t dirty = __atomic_load_n(&g_cache_dirty_count, __ATOMIC_ACQUIRE);
    if (dirty == 0U) {
        fsd_nevfs_cache_reset();
        return;
    }
    // Preserve unflushed dirty blocks across block-queue reconnects (and keep
    // their exact cache slots intact for any in-flight flush retry), while
    // dropping clean entries that could be stale after a backend restart.
    neva_log_u64(NEVA_LOG_WARN,
                 "FSD_BCACHE: reconnect preserving dirty blocks=", dirty);
    uint32_t gen = g_cache_gen;
    uint32_t live_dirty = 0U;
    for (uint32_t s = 0U; s < FSD_NEVFS_CACHE_SETS; s++) {
        for (uint32_t w = 0U; w < FSD_NEVFS_CACHE_WAYS; w++) {
            if (g_cache_meta[s][w].gen != gen) continue;
            if (g_cache_meta[s][w].dirty) {
                live_dirty++;
            } else {
                g_cache_meta[s][w].gen = 0U;
            }
        }
    }
    __atomic_store_n(&g_cache_dirty_count, live_dirty, __ATOMIC_RELEASE);
    g_ra_valid = 0U;
    g_ra_streak = 0U;
    if (state && state->nevfs_native && live_dirty > 0U) {
        state->nevfs.gc_data_dirty = 1U;
        state->nevfs.dirty_write_seq++;
    }
}

int fsd_bcache_has_dirty(void) {
    return __atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED) != 0U;
}

static int cache_find_way(uint32_t set, uint32_t block) {
    uint32_t gen = g_cache_gen;
    for (uint32_t w = 0U; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_cache_meta[set][w].gen == gen
            && g_cache_meta[set][w].block == block) {
            return (int)w;
        }
    }
    return -1;
}

static int cache_contains(uint32_t block) {
    return cache_find_way(cache_set_index(block), block) >= 0;
}

static int cache_set_has_clean_way(uint32_t set) {
    uint32_t gen = g_cache_gen;
    for (uint32_t w = 0U; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_cache_meta[set][w].gen != gen || !g_cache_meta[set][w].dirty) {
            return 1;
        }
    }
    return 0;
}

static int cache_lookup(uint32_t block, uint8_t out[NEVFS_BLOCK_SIZE]) {
    uint32_t set = cache_set_index(block);
    int w = cache_find_way(set, block);
    if (w < 0) return 0;
    memcpy(out, g_cache_data[set][w], NEVFS_BLOCK_SIZE);
    g_cache_meta[set][w].lru_tick = ++g_cache_tick;
    return 1;
}

static int cache_flush_dirty_blocks(FsdState* state) {
    uint32_t dirty_total = __atomic_load_n(&g_cache_dirty_count,
                                           __ATOMIC_RELAXED);
    if (!state || dirty_total == 0U) return 0;

    uint32_t gen = g_cache_gen;
    uint32_t max_blocks = (state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
        ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;

    while (__atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED) > 0U) {
        FsdDirtyRef refs[FSD_WB_FLUSH_BATCH_CAP];
        uint32_t n = 0U;
        for (uint32_t s = 0U; s < FSD_NEVFS_CACHE_SETS
             && n < FSD_WB_FLUSH_BATCH_CAP; s++) {
            for (uint32_t w = 0U; w < FSD_NEVFS_CACHE_WAYS
                 && n < FSD_WB_FLUSH_BATCH_CAP; w++) {
                if (g_cache_meta[s][w].gen == gen && g_cache_meta[s][w].dirty) {
                    refs[n++] = (FsdDirtyRef){
                        .block = g_cache_meta[s][w].block,
                        .set = (uint16_t)s,
                        .way = (uint16_t)w,
                    };
                }
            }
        }
        if (n == 0U) {
            __atomic_store_n(&g_cache_dirty_count, 0U, __ATOMIC_RELEASE);
            break;
        }
        // Insertion sort by block number so adjacent blocks coalesce cleanly.
        for (uint32_t i = 1U; i < n; i++) {
            FsdDirtyRef key = refs[i];
            uint32_t j = i;
            while (j > 0U && refs[j - 1U].block > key.block) {
                refs[j] = refs[j - 1U];
                j--;
            }
            refs[j] = key;
        }

        uint32_t pos = 0U;
        while (pos < n) {
            FsdBlockBatchReq batch[FSD_QUEUE_DEPTH];
            uint32_t bcount = 0U;
            uint32_t data_cursor = 0U;
            uint32_t region_bytes = state->data_bytes
                ? state->data_bytes : FSD_DATA_BYTES;
            uint32_t active_depth = (state->ring && state->ring->queue_depth)
                ? state->ring->queue_depth : 1U;
            if (active_depth > FSD_QUEUE_DEPTH) active_depth = FSD_QUEUE_DEPTH;
            uint32_t batch_start = pos;

            while (pos < n && bcount < active_depth) {
                uint32_t run_start = pos;
                uint32_t start_blk = refs[pos].block;
                uint32_t run_len = 1U;
                while (pos + run_len < n
                       && run_len < max_blocks
                       && refs[pos + run_len].block == start_blk + run_len
                       && (run_len + 1U) * NEVFS_BLOCK_SIZE
                              <= region_bytes - data_cursor) {
                    run_len++;
                }
                uint32_t run_bytes = run_len * NEVFS_BLOCK_SIZE;
                if (bcount > 0U && run_bytes > region_bytes - data_cursor) {
                    break;
                }
                if (run_len == 1U) {
                    FsdDirtyRef r = refs[run_start];
                    batch[bcount++] = (FsdBlockBatchReq){
                        .opcode = NEVA_BLOCK_OP_WRITE,
                        .flags = 0U,
                        .sector = (uint64_t)start_blk * NEVFS_SECTORS_PER_BLOCK,
                        .sector_count = NEVFS_SECTORS_PER_BLOCK,
                        .bytes = g_cache_data[r.set][r.way],
                    };
                } else {
                    // Stage contiguous blocks directly into state->data slice
                    // so block_io submits one single multi-block DMA transfer.
                    uint8_t* dst = state->data + data_cursor;
                    for (uint32_t k = 0U; k < run_len; k++) {
                        FsdDirtyRef r = refs[run_start + k];
                        memcpy(dst + (size_t)k * NEVFS_BLOCK_SIZE,
                               g_cache_data[r.set][r.way], NEVFS_BLOCK_SIZE);
                    }
                    batch[bcount++] = (FsdBlockBatchReq){
                        .opcode = NEVA_BLOCK_OP_WRITE,
                        .flags = 0U,
                        .sector = (uint64_t)start_blk * NEVFS_SECTORS_PER_BLOCK,
                        .sector_count = run_len * NEVFS_SECTORS_PER_BLOCK,
                        .bytes = dst,
                    };
                }
                data_cursor += run_bytes;
                pos += run_len;
            }
            if (fsd_block_submit_batch(state, batch, bcount) < 0) {
                return -1;
            }
            uint32_t cleared = pos - batch_start;
            for (uint32_t i = batch_start; i < pos; i++) {
                g_cache_meta[refs[i].set][refs[i].way].dirty = 0U;
            }
            uint32_t cur = __atomic_load_n(&g_cache_dirty_count,
                                           __ATOMIC_RELAXED);
            __atomic_store_n(&g_cache_dirty_count,
                             cur > cleared ? cur - cleared : 0U,
                             __ATOMIC_RELEASE);
        }
    }
    return 0;
}

static uint32_t cache_pick_clean_victim(uint32_t set, int* found_clean) {
    uint32_t gen = g_cache_gen;
    uint32_t victim = 0U;
    uint64_t oldest_tick = UINT64_MAX;
    int any_clean = 0;
    for (uint32_t w = 0U; w < FSD_NEVFS_CACHE_WAYS; w++) {
        if (g_cache_meta[set][w].gen != gen) {
            *found_clean = 1;
            return w;
        }
        if (!g_cache_meta[set][w].dirty
            && g_cache_meta[set][w].lru_tick < oldest_tick) {
            oldest_tick = g_cache_meta[set][w].lru_tick;
            victim = w;
            any_clean = 1;
        }
    }
    *found_clean = any_clean;
    return victim;
}

static int cache_put_ex(FsdState* state, uint32_t block,
                        const uint8_t in[NEVFS_BLOCK_SIZE],
                        int mark_dirty, int allow_flush,
                        uint8_t** slot_data_out) {
    uint32_t set = cache_set_index(block);
    uint32_t gen = g_cache_gen;
    int existing = cache_find_way(set, block);
    if (existing >= 0) {
        if (in && g_cache_data[set][existing] != in) {
            memcpy(g_cache_data[set][existing], in, NEVFS_BLOCK_SIZE);
        }
        g_cache_meta[set][existing].lru_tick = ++g_cache_tick;
        if (mark_dirty && !g_cache_meta[set][existing].dirty) {
            g_cache_meta[set][existing].dirty = 1U;
            uint32_t cur = __atomic_load_n(&g_cache_dirty_count,
                                           __ATOMIC_RELAXED);
            __atomic_store_n(&g_cache_dirty_count, cur + 1U, __ATOMIC_RELEASE);
        } else if (!mark_dirty && g_cache_meta[set][existing].dirty) {
            g_cache_meta[set][existing].dirty = 0U;
            uint32_t cur = __atomic_load_n(&g_cache_dirty_count,
                                           __ATOMIC_RELAXED);
            if (cur > 0U) {
                __atomic_store_n(&g_cache_dirty_count, cur - 1U,
                                 __ATOMIC_RELEASE);
            }
        }
        if (slot_data_out) *slot_data_out = g_cache_data[set][existing];
        return 0;
    }

    int found_clean = 0;
    uint32_t victim = cache_pick_clean_victim(set, &found_clean);
    if (!found_clean) {
        if (!allow_flush) return 1; // Skip speculative prefetch install
        if (cache_flush_dirty_blocks(state) < 0) return -1;
        victim = cache_pick_clean_victim(set, &found_clean);
    }
    g_cache_meta[set][victim].block = block;
    g_cache_meta[set][victim].gen = gen;
    g_cache_meta[set][victim].dirty = mark_dirty ? 1U : 0U;
    g_cache_meta[set][victim].lru_tick = ++g_cache_tick;
    if (in) {
        memcpy(g_cache_data[set][victim], in, NEVFS_BLOCK_SIZE);
    }
    if (mark_dirty) {
        uint32_t cur = __atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED);
        __atomic_store_n(&g_cache_dirty_count, cur + 1U, __ATOMIC_RELEASE);
    }
    if (slot_data_out) *slot_data_out = g_cache_data[set][victim];
    return 0;
}

static void cache_update_if_present(uint32_t block,
                                    const uint8_t in[NEVFS_BLOCK_SIZE],
                                    int clear_dirty) {
    uint32_t set = cache_set_index(block);
    int w = cache_find_way(set, block);
    if (w < 0) return;
    if (g_cache_data[set][w] != in) {
        memcpy(g_cache_data[set][w], in, NEVFS_BLOCK_SIZE);
    }
    if (clear_dirty && g_cache_meta[set][w].dirty) {
        g_cache_meta[set][w].dirty = 0U;
        uint32_t cur = __atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED);
        if (cur > 0U) {
            __atomic_store_n(&g_cache_dirty_count, cur - 1U, __ATOMIC_RELEASE);
        }
    }
}

static void cache_invalidate(uint32_t block) {
    uint32_t set = cache_set_index(block);
    int w = cache_find_way(set, block);
    if (w < 0) return;
    if (g_cache_meta[set][w].dirty) {
        g_cache_meta[set][w].dirty = 0U;
        uint32_t cur = __atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED);
        if (cur > 0U) {
            __atomic_store_n(&g_cache_dirty_count, cur - 1U, __ATOMIC_RELEASE);
        }
    }
    g_cache_meta[set][w].gen = 0U;
}

// Shared read-only 4 KiB block cache for dynamic FAT32 and ext4 backends.
const uint8_t* fsd_bcache_get_ro(FsdState* state, uint32_t block4k) {
    if (!state) return NULL;
    uint32_t set = cache_set_index(block4k);
    int w = cache_find_way(set, block4k);
    if (w >= 0) {
        g_cache_meta[set][w].lru_tick = ++g_cache_tick;
        return g_cache_data[set][w];
    }
    uint64_t start_sec = (uint64_t)block4k * NEVFS_SECTORS_PER_BLOCK;
    if (start_sec >= state->sector_count) return NULL;
    uint32_t secs = NEVFS_SECTORS_PER_BLOCK;
    if (secs > state->sector_count - start_sec) {
        secs = (uint32_t)(state->sector_count - start_sec);
    }
    int found_clean = 0;
    uint32_t victim = cache_pick_clean_victim(set, &found_clean);
    if (!found_clean) {
        if (cache_flush_dirty_blocks(state) < 0) return NULL;
        victim = cache_pick_clean_victim(set, &found_clean);
    }
    uint8_t* dst = g_cache_data[set][victim];
    if (fsd_block_submit(state, start_sec, secs, dst) < 0) {
        g_cache_meta[set][victim].gen = 0U;
        return NULL;
    }
    if (secs < NEVFS_SECTORS_PER_BLOCK) {
        memset(dst + (size_t)secs * 512U, 0,
               (size_t)(NEVFS_SECTORS_PER_BLOCK - secs) * 512U);
    }
    g_cache_meta[set][victim].block = block4k;
    g_cache_meta[set][victim].gen = g_cache_gen;
    g_cache_meta[set][victim].dirty = 0U;
    g_cache_meta[set][victim].lru_tick = ++g_cache_tick;
    return dst;
}

const uint8_t* fsd_bcache_get_sector(FsdState* state, uint64_t sector) {
    if (!state || sector >= state->sector_count) return NULL;
    uint32_t block4k = (uint32_t)(sector >> 3);
    const uint8_t* blk = fsd_bcache_get_ro(state, block4k);
    if (!blk) return NULL;
    return blk + (size_t)(sector & 7U) * 512U;
}

static uint32_t compute_adaptive_ra(const FsdState* state, uint32_t block) {
    if (g_ra_valid && block == g_ra_last_block + 1U) {
        if (g_ra_streak < 4U) g_ra_streak++;
    } else {
        g_ra_streak = 0U;
    }
    g_ra_last_block = block;
    g_ra_valid = 1U;

    uint32_t ra = (g_ra_streak == 0U) ? 1U
        : (g_ra_streak == 1U) ? 4U
        : (g_ra_streak == 2U) ? 8U : FSD_NEVFS_READAHEAD_MAX;
    if (ra <= 1U || !state || nevfs_is_journal_block(state, block)) {
        return 1U;
    }
    uint32_t max_blocks = (state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
        ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;
    if (state->data_bytes >= NEVFS_BLOCK_SIZE) {
        uint32_t data_blocks = state->data_bytes / NEVFS_BLOCK_SIZE;
        if (data_blocks < max_blocks) max_blocks = data_blocks;
    }
    uint64_t total_blocks = state->sector_count / NEVFS_SECTORS_PER_BLOCK;
    if ((uint64_t)block >= total_blocks || max_blocks <= 1U) return 1U;
    uint64_t rem = total_blocks - (uint64_t)block;
    if (rem < ra) ra = (uint32_t)rem;
    if (max_blocks < ra) ra = max_blocks;
    for (uint32_t i = 1U; i < ra; i++) {
        if (nevfs_is_journal_block(state, block + i)
            || cache_contains(block + i)) {
            ra = i;
            break;
        }
    }
    return ra;
}

static int nevfs_io_read_block_internal(FsdState* state, uint32_t block,
                                        uint8_t out[NEVFS_BLOCK_SIZE],
                                        const uint8_t** pin_out) {
    uint32_t set = cache_set_index(block);
    int w = cache_find_way(set, block);
    if (w >= 0) {
        g_cache_meta[set][w].lru_tick = ++g_cache_tick;
        if (out) memcpy(out, g_cache_data[set][w], NEVFS_BLOCK_SIZE);
        if (pin_out) *pin_out = g_cache_data[set][w];
        return 0;
    }
    int journal = nevfs_is_journal_block(state, block);
    if (!journal && !cache_set_has_clean_way(set)) {
        if (cache_flush_dirty_blocks(state) < 0) return -1;
    }
    uint32_t ra = journal ? 1U : compute_adaptive_ra(state, block);
    if (ra > 1U) {
        // Read directly into state->data (zero-copy bounce elimination) and
        // install block 0 first (guaranteed clean way), then RA blocks into
        // clean ways only so state->data is never clobbered by a flush.
        if (fsd_block_submit(state,
                             (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                             ra * NEVFS_SECTORS_PER_BLOCK,
                             state->data) >= 0) {
            if (out) memcpy(out, state->data, NEVFS_BLOCK_SIZE);
            uint8_t* pinned = NULL;
            for (uint32_t i = ra; i > 1U; i--) {
                uint32_t idx = i - 1U;
                (void)cache_put_ex(state, block + idx,
                                   state->data + (size_t)idx * NEVFS_BLOCK_SIZE,
                                   0, 0, NULL);
            }
            if (cache_put_ex(state, block, state->data, 0, 0, &pinned) == 0) {
                if (pin_out) *pin_out = pinned;
                return 0;
            }
            if (pin_out) *pin_out = state->data;
            return 0;
        }
    }
    if (journal) {
        uint8_t* dst = out ? out : state->data;
        if (fsd_block_submit(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                             NEVFS_SECTORS_PER_BLOCK, dst) < 0) {
            return -1;
        }
        if (pin_out) *pin_out = dst;
        return 0;
    }
    uint8_t* slot = NULL;
    if (cache_put_ex(state, block, NULL, 0, 1, &slot) < 0 || !slot) {
        return -1;
    }
    if (fsd_block_submit(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                         NEVFS_SECTORS_PER_BLOCK, slot) < 0) {
        cache_invalidate(block);
        return -1;
    }
    if (out) memcpy(out, slot, NEVFS_BLOCK_SIZE);
    if (pin_out) *pin_out = slot;
    return 0;
}

static int nevfs_io_read_block(void* ctx, uint32_t block,
                               uint8_t out[NEVFS_BLOCK_SIZE]) {
    return nevfs_io_read_block_internal((FsdState*)ctx, block, out, NULL);
}

static const uint8_t* nevfs_io_read_block_pin(void* ctx, uint32_t block) {
    const uint8_t* ptr = NULL;
    if (nevfs_io_read_block_internal((FsdState*)ctx, block, NULL, &ptr) < 0) {
        return NULL;
    }
    return ptr;
}

static int nevfs_io_read_blocks_ex(FsdState* state, uint32_t start_block,
                                   uint32_t count, uint8_t* out,
                                   int populate_cache) {
    if (count == 0U) return 0;
    if (count == 1U && populate_cache) {
        return nevfs_io_read_block(state, start_block, out);
    }
    uint32_t max_blocks = (state && state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
        ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;

    uint32_t pos = 0U;
    while (pos < count) {
        FsdBlockBatchReq batch[FSD_QUEUE_DEPTH];
        uint32_t run_offsets[FSD_QUEUE_DEPTH];
        uint32_t run_counts[FSD_QUEUE_DEPTH];
        uint32_t bcount = 0U;
        uint32_t region_bytes = state->data_bytes
            ? state->data_bytes : FSD_DATA_BYTES;
        uint32_t bytes_used = 0U;

        while (pos < count && bcount < FSD_QUEUE_DEPTH) {
            // Serve cached blocks immediately without breaking on later hits.
            while (pos < count
                   && cache_lookup(start_block + pos,
                                   out + (size_t)pos * NEVFS_BLOCK_SIZE)) {
                pos++;
            }
            if (pos >= count) break;
            uint32_t run_start = pos;
            uint32_t run_len = 1U;
            while (pos + run_len < count && run_len < max_blocks
                   && !cache_contains(start_block + pos + run_len)) {
                uint32_t next_bytes = (run_len + 1U) * NEVFS_BLOCK_SIZE;
                if (bcount > 0U && next_bytes > region_bytes - bytes_used) {
                    break;
                }
                if (next_bytes > region_bytes) break;
                run_len++;
            }
            uint32_t run_bytes = run_len * NEVFS_BLOCK_SIZE;
            if (bcount > 0U && run_bytes > region_bytes - bytes_used) break;
            run_offsets[bcount] = run_start;
            run_counts[bcount] = run_len;
            batch[bcount++] = (FsdBlockBatchReq){
                .opcode = NEVA_BLOCK_OP_READ,
                .flags = 0U,
                .sector = (uint64_t)(start_block + run_start)
                    * NEVFS_SECTORS_PER_BLOCK,
                .sector_count = run_len * NEVFS_SECTORS_PER_BLOCK,
                .bytes = out + (size_t)run_start * NEVFS_BLOCK_SIZE,
            };
            bytes_used += run_bytes;
            pos += run_len;
        }
        if (bcount == 0U) break;
        if (fsd_block_submit_batch(state, batch, bcount) < 0) {
            return -1;
        }
        for (uint32_t b = 0U; b < bcount; b++) {
            uint32_t rstart = run_offsets[b];
            uint32_t rlen = run_counts[b];
            for (uint32_t i = 0U; i < rlen; i++) {
                uint32_t blk = start_block + rstart + i;
                const uint8_t* src = out + (size_t)(rstart + i) * NEVFS_BLOCK_SIZE;
                if (populate_cache && count <= 16U
                    && !nevfs_is_journal_block(state, blk)) {
                    (void)cache_put_ex(state, blk, src, 0, 0, NULL);
                } else {
                    cache_update_if_present(blk, src, 0);
                }
            }
        }
    }
    return 0;
}

static int nevfs_io_read_blocks(void* ctx, uint32_t start_block,
                                uint32_t count, uint8_t* out) {
    return nevfs_io_read_blocks_ex((FsdState*)ctx, start_block, count, out, 1);
}

static int nevfs_io_read_blocks_nocache(void* ctx, uint32_t start_block,
                                        uint32_t count, uint8_t* out) {
    return nevfs_io_read_blocks_ex((FsdState*)ctx, start_block, count, out, 0);
}

static int nevfs_io_write_block(void* ctx, uint32_t block,
                                const uint8_t in[NEVFS_BLOCK_SIZE]) {
    FsdState* state = ctx;
    if (state && state->nevfs.deferred_flush && !state->wb_passthrough
        && !nevfs_is_journal_block(state, block)) {
        if (cache_put_ex(state, block, in, 1, 1, NULL) < 0) return -1;
        if (__atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED)
            >= FSD_WB_DIRTY_HIGH_WATER) {
            if (cache_flush_dirty_blocks(state) < 0) return -1;
        }
        return 0;
    }
    if (fsd_block_write_nofua(state, (uint64_t)block * NEVFS_SECTORS_PER_BLOCK,
                              NEVFS_SECTORS_PER_BLOCK,
                              (uint8_t*)(uintptr_t)in) < 0) {
        cache_invalidate(block);
        return -1;
    }
    if (!nevfs_is_journal_block(state, block)) {
        (void)cache_put_ex(state, block, in, 0, 1, NULL);
    } else {
        cache_update_if_present(block, in, 1);
    }
    return 0;
}

static int nevfs_io_write_blocks(void* ctx, uint32_t start_block,
                                 uint32_t count, const uint8_t* in) {
    FsdState* state = ctx;
    if (state && state->nevfs.deferred_flush && !state->wb_passthrough
        && count <= 16U) {
        int all_non_journal = 1;
        for (uint32_t i = 0U; i < count; i++) {
            if (nevfs_is_journal_block(state, start_block + i)) {
                all_non_journal = 0;
                break;
            }
        }
        if (all_non_journal) {
            for (uint32_t i = 0U; i < count; i++) {
                if (cache_put_ex(state, start_block + i,
                                 in + (size_t)i * NEVFS_BLOCK_SIZE,
                                 1, 1, NULL) < 0) {
                    return -1;
                }
            }
            if (__atomic_load_n(&g_cache_dirty_count, __ATOMIC_RELAXED)
                >= FSD_WB_DIRTY_HIGH_WATER) {
                if (cache_flush_dirty_blocks(state) < 0) return -1;
            }
            return 0;
        }
    }
    if (fsd_block_extent_flags(state, NEVA_BLOCK_OP_WRITE,
                               (uint64_t)start_block * NEVFS_SECTORS_PER_BLOCK,
                               count * NEVFS_SECTORS_PER_BLOCK,
                               (uint8_t*)(uintptr_t)in, 0U) < 0) {
        for (uint32_t b = 0U; b < count; b++) {
            cache_invalidate(start_block + b);
        }
        return -1;
    }
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t blk = start_block + i;
        const uint8_t* src = in + (size_t)i * NEVFS_BLOCK_SIZE;
        if (count <= 16U && !nevfs_is_journal_block(state, blk)) {
            (void)cache_put_ex(state, blk, src, 0, 1, NULL);
        } else {
            cache_update_if_present(blk, src, 1);
        }
    }
    return 0;
}

static int nevfs_io_write_batch(void* ctx, const NevfsBlockWriteRun* runs,
                                uint32_t run_count, int bypass_wb) {
    FsdState* state = ctx;
    (void)bypass_wb;
    if (!state || !runs || run_count == 0U) return 0;
    uint32_t max_blocks = (state->max_request_sectors >= NEVFS_SECTORS_PER_BLOCK)
        ? (state->max_request_sectors / NEVFS_SECTORS_PER_BLOCK) : 1U;

    FsdBlockBatchReq batch[NEVFS_TX_MAX_BLOCKS];
    uint32_t bcount = 0U;
    for (uint32_t r = 0U; r < run_count; r++) {
        uint32_t done = 0U;
        while (done < runs[r].count) {
            uint32_t chunk = runs[r].count - done;
            if (chunk > max_blocks) chunk = max_blocks;
            batch[bcount++] = (FsdBlockBatchReq){
                .opcode = NEVA_BLOCK_OP_WRITE,
                .flags = 0U,
                .sector = (uint64_t)(runs[r].start_block + done)
                    * NEVFS_SECTORS_PER_BLOCK,
                .sector_count = chunk * NEVFS_SECTORS_PER_BLOCK,
                .bytes = (uint8_t*)(uintptr_t)(
                    runs[r].data + (size_t)done * NEVFS_BLOCK_SIZE),
            };
            done += chunk;
            if (bcount == NEVFS_TX_MAX_BLOCKS) {
                if (fsd_block_submit_batch(state, batch, bcount) < 0) {
                    for (uint32_t k = 0U; k < run_count; k++) {
                        for (uint32_t b = 0U; b < runs[k].count; b++) {
                            cache_invalidate(runs[k].start_block + b);
                        }
                    }
                    return -1;
                }
                bcount = 0U;
            }
        }
    }
    if (bcount > 0U && fsd_block_submit_batch(state, batch, bcount) < 0) {
        for (uint32_t k = 0U; k < run_count; k++) {
            for (uint32_t b = 0U; b < runs[k].count; b++) {
                cache_invalidate(runs[k].start_block + b);
            }
        }
        return -1;
    }
    for (uint32_t r = 0U; r < run_count; r++) {
        for (uint32_t b = 0U; b < runs[r].count; b++) {
            uint32_t blk = runs[r].start_block + b;
            const uint8_t* src = runs[r].data + (size_t)b * NEVFS_BLOCK_SIZE;
            if (!nevfs_is_journal_block(state, blk)) {
                (void)cache_put_ex(state, blk, src, 0, 1, NULL);
            } else {
                cache_update_if_present(blk, src, 1);
            }
        }
    }
    return 0;
}

static int nevfs_io_flush_dirty(void* ctx) {
    return cache_flush_dirty_blocks((FsdState*)ctx);
}

static int nevfs_io_flush(void* ctx) {
    return fsd_journal_flush((FsdState*)ctx);
}

int fsd_nevfs_sync_unlocked(FsdState* state) {
    if (!state || !state->nevfs_native) return NEVFS_OK;
    fsd_lock(state);
    state->wb_passthrough = 1U;
    int rc = nevfs_flush_pending(&state->nevfs, 1);
    state->wb_passthrough = 0U;
    fsd_unlock(state);
    return rc;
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

uint64_t fsd_nevfs_object_id_caps(uint64_t tag, uint32_t ino, uint32_t gen,
                                  uint64_t caps) {
    return tag | (caps & FSD_NEVFS_CAP_MASK)
        | (((uint64_t)gen & 0xFFFFFFFFULL) << 24)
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
    if (expected_tag == FSD_NEVFS_FILE_TAG || expected_tag == FSD_NEVFS_PAGER_TAG) {
        if ((caps & ~FSD_DIR_CAP_WRITE) != 0) return -1;
    } else if (expected_tag != FSD_NEVFS_DIR_TAG && caps != 0) {
        return -1;
    }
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
        .read_block_pin = nevfs_io_read_block_pin,
        .read_blocks_nocache = nevfs_io_read_blocks_nocache,
        .write_batch = nevfs_io_write_batch,
        .flush_dirty = nevfs_io_flush_dirty,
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
