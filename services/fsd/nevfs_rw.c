#include "nevfs_rw.h"

#include <string.h>

#define NEVFS_SB_BLOCK 1U
#define NEVFS_GDT_BLOCK 2U
#define NEVFS_ICACHE_SETS 512U
#define NEVFS_ICACHE_WAYS 2U
#define NEVFS_DCACHE_SETS 1024U
#define NEVFS_DCACHE_WAYS 2U
#define NEVFS_DCACHE_NAME_MAX 128U

typedef struct {
    const NevfsFs* owner;
    uint64_t mount_seq;
    uint64_t lru_tick;
    uint32_t ino;
    NevfsInode inode;
} NevfsInodeCacheEntry;

typedef struct {
    const NevfsFs* owner;
    uint64_t mount_seq;
    uint64_t lru_tick;
    uint32_t dir_ino;
    uint32_t dir_gen;
    uint32_t name_hash;
    uint32_t child_ino;
    uint16_t name_len;
    uint8_t name[NEVFS_DCACHE_NAME_MAX];
} NevfsDentryCacheEntry;

static uint64_t g_nevfs_next_mount_seq = 1ULL;
static uint64_t g_nevfs_icache_tick;
static uint64_t g_nevfs_dcache_tick;
static NevfsInodeCacheEntry g_nevfs_icache[NEVFS_ICACHE_SETS][NEVFS_ICACHE_WAYS];
static NevfsDentryCacheEntry g_nevfs_dcache[NEVFS_DCACHE_SETS][NEVFS_DCACHE_WAYS];

static inline uint32_t icache_set(uint32_t ino) {
    // Multiplicative hash eliminates NEVFS_INODES_PER_GROUP (2048) aliasing.
    return ((ino * 2654435761U) >> 23) & (NEVFS_ICACHE_SETS - 1U);
}

static inline uint32_t dcache_set(uint32_t h) {
    return (h ^ (h >> 10)) & (NEVFS_DCACHE_SETS - 1U);
}

static void nevfs_cache_bump_mount(NevfsFs* fs) {
    if (!fs) return;
    uint64_t seq = ++g_nevfs_next_mount_seq;
    if (seq == 0ULL) {
        memset(g_nevfs_icache, 0, sizeof(g_nevfs_icache));
        memset(g_nevfs_dcache, 0, sizeof(g_nevfs_dcache));
        seq = ++g_nevfs_next_mount_seq;
    }
    fs->mount_seq = seq;
}

static void icache_invalidate_ino(const NevfsFs* fs, uint32_t ino) {
    if (!fs || fs->mount_seq == 0ULL) return;
    uint32_t s = icache_set(ino);
    for (uint32_t w = 0U; w < NEVFS_ICACHE_WAYS; w++) {
        NevfsInodeCacheEntry* e = &g_nevfs_icache[s][w];
        if (e->owner == fs && e->mount_seq == fs->mount_seq && e->ino == ino) {
            e->mount_seq = 0ULL;
        }
    }
}

static int icache_lookup(const NevfsFs* fs, uint32_t ino, NevfsInode* out) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_active != 0U) return 0;
    uint32_t s = icache_set(ino);
    for (uint32_t w = 0U; w < NEVFS_ICACHE_WAYS; w++) {
        NevfsInodeCacheEntry* e = &g_nevfs_icache[s][w];
        if (e->owner == fs && e->mount_seq == fs->mount_seq && e->ino == ino) {
            e->lru_tick = ++g_nevfs_icache_tick;
            *out = e->inode;
            return 1;
        }
    }
    return 0;
}

static void icache_put(const NevfsFs* fs, uint32_t ino, const NevfsInode* in) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_active != 0U) return;
    uint32_t s = icache_set(ino);
    uint32_t victim = 0U;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t w = 0U; w < NEVFS_ICACHE_WAYS; w++) {
        NevfsInodeCacheEntry* e = &g_nevfs_icache[s][w];
        if (e->owner == fs && e->mount_seq == fs->mount_seq && e->ino == ino) {
            e->inode = *in;
            e->lru_tick = ++g_nevfs_icache_tick;
            return;
        }
        if (e->mount_seq != fs->mount_seq || e->owner != fs) {
            victim = w;
            oldest = 0ULL;
        } else if (e->lru_tick < oldest) {
            oldest = e->lru_tick;
            victim = w;
        }
    }
    g_nevfs_icache[s][victim] = (NevfsInodeCacheEntry){
        .owner = fs,
        .mount_seq = fs->mount_seq,
        .lru_tick = ++g_nevfs_icache_tick,
        .ino = ino,
        .inode = *in,
    };
}

static uint32_t dcache_hash(uint32_t dir_ino, const uint8_t* name,
                            uint16_t name_len) {
    uint32_t h = 2166136261U ^ dir_ino;
    h *= 16777619U;
    for (uint16_t i = 0U; i < name_len; i++) {
        h ^= name[i];
        h *= 16777619U;
    }
    return h;
}

static int dcache_lookup(const NevfsFs* fs, uint32_t dir_ino,
                         uint32_t dir_gen, const uint8_t* name,
                         uint16_t name_len, uint32_t* child_ino_out) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_active != 0U
        || name_len == 0U || name_len > NEVFS_DCACHE_NAME_MAX) {
        return 0;
    }
    uint32_t h = dcache_hash(dir_ino, name, name_len);
    uint32_t s = dcache_set(h);
    for (uint32_t w = 0U; w < NEVFS_DCACHE_WAYS; w++) {
        NevfsDentryCacheEntry* e = &g_nevfs_dcache[s][w];
        if (e->owner == fs && e->mount_seq == fs->mount_seq
            && e->dir_ino == dir_ino && e->dir_gen == dir_gen
            && e->name_hash == h && e->name_len == name_len
            && memcmp(e->name, name, name_len) == 0) {
            e->lru_tick = ++g_nevfs_dcache_tick;
            *child_ino_out = e->child_ino;
            return 1;
        }
    }
    return 0;
}

static void dcache_put(const NevfsFs* fs, uint32_t dir_ino,
                       uint32_t dir_gen, const uint8_t* name,
                       uint16_t name_len, uint32_t child_ino) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_active != 0U
        || name_len == 0U || name_len > NEVFS_DCACHE_NAME_MAX) {
        return;
    }
    uint32_t h = dcache_hash(dir_ino, name, name_len);
    uint32_t s = dcache_set(h);
    uint32_t victim = 0U;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t w = 0U; w < NEVFS_DCACHE_WAYS; w++) {
        NevfsDentryCacheEntry* e = &g_nevfs_dcache[s][w];
        if (e->owner == fs && e->mount_seq == fs->mount_seq
            && e->dir_ino == dir_ino && e->dir_gen == dir_gen
            && e->name_hash == h && e->name_len == name_len
            && memcmp(e->name, name, name_len) == 0) {
            e->child_ino = child_ino;
            e->lru_tick = ++g_nevfs_dcache_tick;
            return;
        }
        if (e->mount_seq != fs->mount_seq || e->owner != fs) {
            victim = w;
            oldest = 0ULL;
        } else if (e->lru_tick < oldest) {
            oldest = e->lru_tick;
            victim = w;
        }
    }
    NevfsDentryCacheEntry* dst = &g_nevfs_dcache[s][victim];
    dst->owner = fs;
    dst->mount_seq = fs->mount_seq;
    dst->lru_tick = ++g_nevfs_dcache_tick;
    dst->dir_ino = dir_ino;
    dst->dir_gen = dir_gen;
    dst->name_hash = h;
    dst->child_ino = child_ino;
    dst->name_len = name_len;
    memcpy(dst->name, name, name_len);
}

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t count;
    uint32_t payload_crc32;
    uint32_t header_crc32;
    uint32_t targets[NEVFS_TX_MAX_BLOCKS];
} NevfsJournalHeader;

static inline uint16_t get_le16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t get_le64(const uint8_t* p) {
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static inline void put_le16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void put_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline void put_le64(uint8_t* p, uint64_t v) {
    put_le32(p, (uint32_t)(v & 0xFFFFFFFFU));
    put_le32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFU));
}

// Pure-C De Bruijn CTZ for 32-bit words (zero libgcc dependency on ARM64/MIPS32).
static inline uint32_t nevfs_ctz32(uint32_t v) {
    static const uint8_t lut[32] = {
        0, 1, 28, 2, 29, 14, 24, 3, 30, 22, 20, 15, 25, 17, 4, 8,
        31, 27, 13, 23, 21, 19, 16, 7, 26, 12, 18, 6, 11, 5, 10, 9,
    };
    return lut[((uint32_t)((v & (0U - v)) * 0x077CB531U)) >> 27];
}

// Pure-C slicing-by-4 IEEE CRC32 (~3-4x faster than 1-byte serial table).
static uint32_t g_nevfs_crc32_tables[4][256];
static uint8_t g_nevfs_crc32_ready;

static void crc32_init_table(void) {
    if (g_nevfs_crc32_ready) return;
    for (uint32_t i = 0U; i < 256U; i++) {
        uint32_t c = i;
        for (uint32_t b = 0U; b < 8U; b++) {
            c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
        }
        g_nevfs_crc32_tables[0][i] = c;
    }
    for (uint32_t i = 0U; i < 256U; i++) {
        uint32_t c = g_nevfs_crc32_tables[0][i];
        for (uint32_t t = 1U; t < 4U; t++) {
            c = (c >> 8) ^ g_nevfs_crc32_tables[0][c & 0xFFU];
            g_nevfs_crc32_tables[t][i] = c;
        }
    }
    g_nevfs_crc32_ready = 1U;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    crc32_init_table();
    size_t i = 0U;
    while (i + 4U <= len) {
        crc ^= get_le32(data + i);
        crc = g_nevfs_crc32_tables[3][crc & 0xFFU]
            ^ g_nevfs_crc32_tables[2][(crc >> 8) & 0xFFU]
            ^ g_nevfs_crc32_tables[1][(crc >> 16) & 0xFFU]
            ^ g_nevfs_crc32_tables[0][(crc >> 24) & 0xFFU];
        i += 4U;
    }
    while (i < len) {
        crc = (crc >> 8) ^ g_nevfs_crc32_tables[0][(crc ^ data[i]) & 0xFFU];
        i++;
    }
    return crc;
}

static uint32_t crc32_bytes(const uint8_t* data, size_t len) {
    return ~crc32_update(0xFFFFFFFFU, data, len);
}

static int valid_name(const uint8_t* name, uint16_t len) {
    if (!name || len == 0 || len > NEVFS_NAME_MAX) return 0;
    if (len == 1 && name[0] == '.') return 0;
    if (len == 2 && name[0] == '.' && name[1] == '.') return 0;
    for (uint16_t i = 0; i < len; i++) {
        if (name[i] == '\0' || name[i] == '/') return 0;
    }
    return 1;
}

static uint16_t dir_rec_len(uint8_t name_len) {
    return (uint16_t)((8U + name_len + 3U) & ~3U);
}

static void dir_hint_set(NevfsFs* fs, uint32_t dir_ino, uint32_t blk_idx) {
    uint32_t slot = dir_ino & 63U;
    fs->dir_hint_ino[slot] = dir_ino;
    fs->dir_hint_blk[slot] = blk_idx;
}

static void dir_hint_min(NevfsFs* fs, uint32_t dir_ino, uint32_t blk_idx) {
    uint32_t slot = dir_ino & 63U;
    if (fs->dir_hint_ino[slot] == dir_ino && blk_idx < fs->dir_hint_blk[slot]) {
        fs->dir_hint_blk[slot] = blk_idx;
    }
}

static uint32_t dir_hint_get(const NevfsFs* fs, uint32_t dir_ino) {
    uint32_t slot = dir_ino & 63U;
    return fs->dir_hint_ino[slot] == dir_ino ? fs->dir_hint_blk[slot] : 0U;
}

static int gc_find_block(const NevfsFs* fs, uint32_t block) {
    for (uint32_t i = 0U; i < fs->gc_count; i++) {
        if (fs->gc_blocks[i] == block) return (int)i;
    }
    return -1;
}

static int tx_find_block(const NevfsFs* fs, uint32_t block) {
    for (uint32_t i = 0U; i < fs->tx_count; i++) {
        if (fs->tx_blocks[i] == block) return (int)i;
    }
    return -1;
}

static uint32_t tx_reserved_sb_gdt_slots(const NevfsFs* fs) {
    if (fs->tx_dirty_groups == 0ULL) return 0U;
    uint32_t need = 0U;
    if (tx_find_block(fs, NEVFS_SB_BLOCK) < 0) need++;
    if (tx_find_block(fs, NEVFS_GDT_BLOCK) < 0) need++;
    return need;
}

static void tx_begin(NevfsFs* fs) {
    fs->tx_count = 0U;
    fs->tx_data_dirty = 0U;
    fs->tx_dirty_groups = 0ULL;
    fs->cached_ind_blk = 0U;
    fs->cached_dbl_blk = 0U;
    fs->tx_snap_free_blocks = fs->free_blocks;
    fs->tx_snap_free_inodes = fs->free_inodes;
    for (uint32_t g = 0U; g < fs->num_groups; g++) {
        fs->tx_snap_group_fb[g] = fs->groups[g].free_blocks;
        fs->tx_snap_group_fi[g] = fs->groups[g].free_inodes;
        fs->tx_snap_group_dirs[g] = fs->groups[g].used_dirs;
    }
    fs->tx_active = 1U;
}

static void tx_abort(NevfsFs* fs) {
    uint32_t meta_blocks = 2U
        + (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U)
            / NEVFS_BLOCK_SIZE;
    if (fs->tx_active) {
        fs->free_blocks = fs->tx_snap_free_blocks;
        fs->free_inodes = fs->tx_snap_free_inodes;
        for (uint32_t g = 0U; g < fs->num_groups; g++) {
            fs->groups[g].free_blocks = fs->tx_snap_group_fb[g];
            fs->groups[g].free_inodes = fs->tx_snap_group_fi[g];
            fs->groups[g].used_dirs = fs->tx_snap_group_dirs[g];
            fs->groups[g].next_block_bit = (uint16_t)meta_blocks;
            fs->groups[g].next_inode_bit = (g == 0U) ? 2U : 0U;
        }
        fs->tx_active = 0U;
    }
    fs->tx_count = 0U;
    fs->tx_data_dirty = 0U;
    fs->tx_dirty_groups = 0ULL;
    fs->cached_ind_blk = 0U;
    fs->cached_dbl_blk = 0U;
}

static const uint8_t* tx_read_pin(NevfsFs* fs, uint32_t block,
                                  uint8_t fallback[NEVFS_BLOCK_SIZE],
                                  int* err_out) {
    if (block >= fs->blocks_count) {
        if (err_out) *err_out = NEVFS_ERR_INVAL;
        return NULL;
    }
    int idx = tx_find_block(fs, block);
    if (idx >= 0) {
        if (err_out) *err_out = NEVFS_OK;
        return fs->tx_data[idx];
    }
    int gidx = gc_find_block(fs, block);
    if (gidx >= 0) {
        if (err_out) *err_out = NEVFS_OK;
        return fs->gc_data[gidx];
    }
    if (fs->io.read_block_pin) {
        const uint8_t* p = fs->io.read_block_pin(fs->io.ctx, block);
        if (!p) {
            if (err_out) *err_out = NEVFS_ERR_IO;
            return NULL;
        }
        if (err_out) *err_out = NEVFS_OK;
        return p;
    }
    if (fs->io.read_block(fs->io.ctx, block, fallback) != 0) {
        if (err_out) *err_out = NEVFS_ERR_IO;
        return NULL;
    }
    if (err_out) *err_out = NEVFS_OK;
    return fallback;
}

static int tx_read(NevfsFs* fs, uint32_t block, uint8_t out[NEVFS_BLOCK_SIZE]) {
    if (block >= fs->blocks_count) return NEVFS_ERR_INVAL;
    int idx = tx_find_block(fs, block);
    if (idx >= 0) {
        memcpy(out, fs->tx_data[idx], NEVFS_BLOCK_SIZE);
        return NEVFS_OK;
    }
    int gidx = gc_find_block(fs, block);
    if (gidx >= 0) {
        memcpy(out, fs->gc_data[gidx], NEVFS_BLOCK_SIZE);
        return NEVFS_OK;
    }
    return fs->io.read_block(fs->io.ctx, block, out) == 0
        ? NEVFS_OK : NEVFS_ERR_IO;
}

static uint8_t* tx_edit(NevfsFs* fs, uint32_t block, int* err_out) {
    if (block >= fs->blocks_count) {
        if (err_out) *err_out = NEVFS_ERR_INVAL;
        return NULL;
    }
    int idx = tx_find_block(fs, block);
    if (idx >= 0) {
        if (fs->cached_ind_blk == block) fs->cached_ind_blk = 0U;
        if (fs->cached_dbl_blk == block) fs->cached_dbl_blk = 0U;
        if (err_out) *err_out = NEVFS_OK;
        return fs->tx_data[idx];
    }
    uint32_t max_blocks = fs->journal_enabled
        ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    uint32_t reserve = (block == NEVFS_SB_BLOCK || block == NEVFS_GDT_BLOCK)
        ? 0U : tx_reserved_sb_gdt_slots(fs);
    if (fs->tx_count + reserve >= max_blocks) {
        if (err_out) *err_out = NEVFS_ERR_NOSPC;
        return NULL;
    }
    int gidx = gc_find_block(fs, block);
    if (gidx >= 0) {
        memcpy(fs->tx_data[fs->tx_count], fs->gc_data[gidx], NEVFS_BLOCK_SIZE);
    } else if (fs->io.read_block(fs->io.ctx, block,
                                 fs->tx_data[fs->tx_count]) != 0) {
        if (err_out) *err_out = NEVFS_ERR_IO;
        return NULL;
    }
    if (fs->cached_ind_blk == block) fs->cached_ind_blk = 0U;
    if (fs->cached_dbl_blk == block) fs->cached_dbl_blk = 0U;
    fs->tx_blocks[fs->tx_count] = block;
    if (err_out) *err_out = NEVFS_OK;
    return fs->tx_data[fs->tx_count++];
}

static uint8_t* tx_edit_zero(NevfsFs* fs, uint32_t block, int* err_out) {
    if (block >= fs->blocks_count) {
        if (err_out) *err_out = NEVFS_ERR_INVAL;
        return NULL;
    }
    int idx = tx_find_block(fs, block);
    if (idx >= 0) {
        memset(fs->tx_data[idx], 0, NEVFS_BLOCK_SIZE);
        if (fs->cached_ind_blk == block) fs->cached_ind_blk = 0U;
        if (fs->cached_dbl_blk == block) fs->cached_dbl_blk = 0U;
        if (err_out) *err_out = NEVFS_OK;
        return fs->tx_data[idx];
    }
    uint32_t max_blocks = fs->journal_enabled
        ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    uint32_t reserve = (block == NEVFS_SB_BLOCK || block == NEVFS_GDT_BLOCK)
        ? 0U : tx_reserved_sb_gdt_slots(fs);
    if (fs->tx_count + reserve >= max_blocks) {
        if (err_out) *err_out = NEVFS_ERR_NOSPC;
        return NULL;
    }
    memset(fs->tx_data[fs->tx_count], 0, NEVFS_BLOCK_SIZE);
    if (fs->cached_ind_blk == block) fs->cached_ind_blk = 0U;
    if (fs->cached_dbl_blk == block) fs->cached_dbl_blk = 0U;
    fs->tx_blocks[fs->tx_count] = block;
    if (err_out) *err_out = NEVFS_OK;
    return fs->tx_data[fs->tx_count++];
}

static int io_read_blocks(NevfsFs* fs, uint32_t start_block, uint32_t count,
                          uint8_t* out, int nocache) {
    if (count == 0U) return 0;
    if (nocache && fs->io.read_blocks_nocache) {
        return fs->io.read_blocks_nocache(fs->io.ctx, start_block, count, out);
    }
    if (count > 1U && fs->io.read_blocks) {
        return fs->io.read_blocks(fs->io.ctx, start_block, count, out);
    }
    for (uint32_t i = 0U; i < count; i++) {
        if (fs->io.read_block(fs->io.ctx, start_block + i,
                              out + (size_t)i * NEVFS_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int io_write_blocks(NevfsFs* fs, uint32_t start_block, uint32_t count,
                           const uint8_t* in) {
    if (count == 0U) return 0;
    if (count > 1U && fs->io.write_blocks) {
        return fs->io.write_blocks(fs->io.ctx, start_block, count, in);
    }
    for (uint32_t i = 0U; i < count; i++) {
        if (fs->io.write_block(fs->io.ctx, start_block + i,
                               in + (size_t)i * NEVFS_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int commit_raw_blocks(NevfsFs* fs, const uint32_t* blocks,
                             uint8_t (*data)[NEVFS_BLOCK_SIZE],
                             uint32_t count, uint8_t data_dirty,
                             int sync_barriers) {
    if (fs->failed) return NEVFS_ERR_IO;
    if (count == 0U) return NEVFS_OK;

    // A journaled commit MUST preserve strict ordering barriers between data,
    // journal payload, journal header, home blocks, and clearing journal_start
    // so a crash or shutdown can never observe a wiped journal with torn home
    // blocks.
    int barrier = sync_barriers || (fs->journal_enabled != 0U);

    if (fs->io.flush_dirty) {
        if (fs->io.flush_dirty(fs->io.ctx) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    }
    if (data_dirty) {
        if (barrier && fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    }

    if (fs->journal_enabled) {
        uint32_t payload_crc = 0xFFFFFFFFU;
        for (uint32_t i = 0U; i < count; i++) {
            payload_crc = crc32_update(payload_crc, data[i], NEVFS_BLOCK_SIZE);
        }
        if (fs->io.write_batch) {
            NevfsBlockWriteRun jrun = {
                .start_block = fs->journal_start + 1U,
                .count = count,
                .data = &data[0][0],
            };
            if (fs->io.write_batch(fs->io.ctx, &jrun, 1U, 1) != 0) {
                fs->failed = 1U;
                return NEVFS_ERR_IO;
            }
        } else if (io_write_blocks(fs, fs->journal_start + 1U, count,
                                   &data[0][0]) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
        payload_crc = ~payload_crc;
        if (barrier && fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }

        fs->journal_seq++;
        memset(fs->jhdr_buf, 0, NEVFS_BLOCK_SIZE);
        put_le32(fs->jhdr_buf + 0, NEVFS_JOURNAL_MAGIC);
        put_le32(fs->jhdr_buf + 4, fs->journal_seq);
        put_le32(fs->jhdr_buf + 8, count);
        put_le32(fs->jhdr_buf + 12, payload_crc);
        for (uint32_t i = 0U; i < count; i++) {
            put_le32(fs->jhdr_buf + 20U + i * 4U, blocks[i]);
        }
        put_le32(fs->jhdr_buf + 16, 0);
        uint32_t hcrc = crc32_bytes(fs->jhdr_buf, sizeof(NevfsJournalHeader));
        put_le32(fs->jhdr_buf + 16, hcrc);

        if (fs->io.write_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0
            || (barrier && fs->io.flush(fs->io.ctx) != 0)) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    }

    // Sort 16-byte permutation indices instead of copying 4 KiB blocks.
    uint8_t order[NEVFS_TX_MAX_BLOCKS];
    for (uint32_t i = 0U; i < count; i++) order[i] = (uint8_t)i;
    for (uint32_t i = 1U; i < count; i++) {
        uint8_t key = order[i];
        uint32_t key_blk = blocks[key];
        uint32_t j = i;
        while (j > 0U && blocks[order[j - 1U]] > key_blk) {
            order[j] = order[j - 1U];
            j--;
        }
        order[j] = key;
    }

    if (fs->io.write_batch) {
        // Submit all non-contiguous home-location blocks in one batched kick.
        NevfsBlockWriteRun runs[NEVFS_TX_MAX_BLOCKS];
        uint32_t rcount = 0U;
        uint32_t idx = 0U;
        while (idx < count) {
            uint8_t first = order[idx];
            uint32_t run_start = blocks[first];
            uint32_t run_len = 1U;
            while (idx + run_len < count
                   && order[idx + run_len] == (uint8_t)(first + run_len)
                   && blocks[order[idx + run_len]] == run_start + run_len) {
                run_len++;
            }
            runs[rcount++] = (NevfsBlockWriteRun){
                .start_block = run_start,
                .count = run_len,
                .data = data[first],
            };
            idx += run_len;
        }
        if (fs->io.write_batch(fs->io.ctx, runs, rcount, 1) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    } else {
        uint32_t idx = 0U;
        while (idx < count) {
            uint8_t first = order[idx];
            uint32_t run_start = blocks[first];
            uint32_t run_len = 1U;
            while (idx + run_len < count
                   && order[idx + run_len] == (uint8_t)(first + run_len)
                   && blocks[order[idx + run_len]] == run_start + run_len) {
                run_len++;
            }
            if (io_write_blocks(fs, run_start, run_len, data[first]) != 0) {
                fs->failed = 1U;
                return NEVFS_ERR_IO;
            }
            idx += run_len;
        }
    }

    if (barrier) {
        if (fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    }

    if (fs->journal_enabled) {
        memset(fs->jhdr_buf, 0, NEVFS_BLOCK_SIZE);
        if (fs->io.write_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0
            || (sync_barriers && fs->io.flush(fs->io.ctx) != 0)) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    }

    if (sync_barriers) {
        __atomic_store_n(&fs->unflushed_tx, 0U, __ATOMIC_RELEASE);
    } else {
        uint32_t prev = __atomic_load_n(&fs->unflushed_tx, __ATOMIC_RELAXED);
        __atomic_store_n(&fs->unflushed_tx, prev + 1U, __ATOMIC_RELEASE);
    }
    return NEVFS_OK;
}

int nevfs_flush_pending(NevfsFs* fs, int sync_disk) {
    if (!fs || !fs->mounted) return NEVFS_ERR_INVAL;
    if (fs->failed) return NEVFS_ERR_IO;

    if (fs->gc_count > 0U) {
        int sync_barriers = sync_disk
            || (__atomic_load_n(&fs->unflushed_tx, __ATOMIC_RELAXED) + 1U
                >= NEVFS_FLUSH_BATCH_THRESHOLD);
        int rc = commit_raw_blocks(fs, fs->gc_blocks, fs->gc_data,
                                   fs->gc_count, fs->gc_data_dirty,
                                   sync_barriers);
        if (rc != NEVFS_OK) return rc;
        __atomic_store_n(&fs->gc_count, 0U, __ATOMIC_RELEASE);
        fs->gc_data_dirty = 0U;
        if (sync_barriers) {
            fs->flushed_seq = fs->dirty_write_seq;
        }
        return NEVFS_OK;
    }

    if (fs->io.flush_dirty) {
        if (fs->io.flush_dirty(fs->io.ctx) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
    }
    if (sync_disk) {
        if (fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1U;
            return NEVFS_ERR_IO;
        }
        __atomic_store_n(&fs->unflushed_tx, 0U, __ATOMIC_RELEASE);
        fs->flushed_seq = fs->dirty_write_seq;
    }
    return NEVFS_OK;
}

int nevfs_has_pending_dirty(const NevfsFs* fs) {
    if (!fs || !fs->mounted) return 0;
    return __atomic_load_n(&fs->gc_count, __ATOMIC_RELAXED) != 0U
        || __atomic_load_n(&fs->unflushed_tx, __ATOMIC_RELAXED) != 0U;
}

void nevfs_mark_flushed(NevfsFs* fs, uint64_t seq) {
    if (!fs) return;
    if (seq > fs->flushed_seq) fs->flushed_seq = seq;
    if (fs->flushed_seq >= fs->dirty_write_seq) {
        __atomic_store_n(&fs->unflushed_tx, 0U, __ATOMIC_RELEASE);
    }
}

static int gc_flush_if_block_present(NevfsFs* fs, uint32_t block) {
    if (fs->gc_count == 0U || gc_find_block(fs, block) < 0) return NEVFS_OK;
    return nevfs_flush_pending(fs, 0);
}

static int tx_flush_dirty_sb_gdt(NevfsFs* fs) {
    uint64_t mask = fs->tx_dirty_groups;
    if (mask == 0ULL) return NEVFS_OK;
    int rc;
    uint8_t* sb = tx_edit(fs, NEVFS_SB_BLOCK, &rc);
    if (!sb) return rc;
    put_le32(sb + 20, fs->free_blocks);
    put_le32(sb + 24, fs->free_inodes);

    uint8_t* gdt = tx_edit(fs, NEVFS_GDT_BLOCK, &rc);
    if (!gdt) return rc;
    for (uint32_t g = 0U; g < fs->num_groups && mask != 0ULL; g++) {
        if ((mask & (1ULL << g)) == 0ULL) continue;
        mask &= ~(1ULL << g);
        uint8_t* bg = gdt + g * 32U;
        put_le16(bg + 12, fs->groups[g].free_blocks);
        put_le16(bg + 14, fs->groups[g].free_inodes);
        put_le16(bg + 16, fs->groups[g].used_dirs);
    }
    fs->tx_dirty_groups = 0ULL;
    return NEVFS_OK;
}

static int tx_commit(NevfsFs* fs) {
    if (fs->failed) return NEVFS_ERR_IO;
    int rc = tx_flush_dirty_sb_gdt(fs);
    if (rc != NEVFS_OK) return rc;
    if (fs->tx_count == 0U) {
        fs->tx_active = 0U;
        return NEVFS_OK;
    }

    if (!fs->deferred_flush) {
        rc = commit_raw_blocks(fs, fs->tx_blocks, fs->tx_data, fs->tx_count,
                               fs->tx_data_dirty, 1);
        if (rc != NEVFS_OK) return rc;
        fs->tx_count = 0U;
        fs->tx_data_dirty = 0U;
        fs->tx_active = 0U;
        return NEVFS_OK;
    }

    // Group-commit coalescing: merge dirty metadata blocks into gc_blocks[]
    // across RPCs until journal_max_entries is reached or sync/idle flushes.
    uint32_t max_blocks = fs->journal_enabled
        ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    uint32_t added = 0U;
    for (uint32_t i = 0U; i < fs->tx_count; i++) {
        if (gc_find_block(fs, fs->tx_blocks[i]) < 0) added++;
    }
    if (fs->gc_count + added > max_blocks) {
        rc = nevfs_flush_pending(fs, 0);
        if (rc != NEVFS_OK) return rc;
    }
    uint32_t gc_n = fs->gc_count;
    for (uint32_t i = 0U; i < fs->tx_count; i++) {
        int existing = gc_find_block(fs, fs->tx_blocks[i]);
        if (existing >= 0) {
            memcpy(fs->gc_data[existing], fs->tx_data[i], NEVFS_BLOCK_SIZE);
        } else {
            fs->gc_blocks[gc_n] = fs->tx_blocks[i];
            memcpy(fs->gc_data[gc_n], fs->tx_data[i], NEVFS_BLOCK_SIZE);
            gc_n++;
        }
    }
    __atomic_store_n(&fs->gc_count, gc_n, __ATOMIC_RELEASE);
    fs->gc_data_dirty |= fs->tx_data_dirty;
    fs->dirty_write_seq++;

    fs->tx_count = 0U;
    fs->tx_data_dirty = 0U;
    fs->tx_active = 0U;
    return NEVFS_OK;
}

static void decode_inode(const uint8_t raw[NEVFS_INODE_SIZE], NevfsInode* out) {
    out->mode = get_le16(raw + 0);
    out->uid = get_le16(raw + 2);
    out->size = get_le32(raw + 4);
    out->atime = get_le64(raw + 8);
    out->mtime = get_le64(raw + 16);
    out->ctime = get_le64(raw + 24);
    out->gid = get_le16(raw + 32);
    out->links_count = get_le16(raw + 34);
    out->blocks = get_le32(raw + 36);
    out->flags = get_le32(raw + 40);
    for (uint32_t i = 0U; i < 14U; i++) {
        out->block[i] = get_le32(raw + 44U + i * 4U);
    }
    out->generation = get_le32(raw + 100);
    if (out->generation == 0U) out->generation = 1U;
    out->change_gen = get_le32(raw + 104);
    if (out->change_gen == 0U) out->change_gen = 1U;
}

static void encode_inode(const NevfsInode* in, uint8_t raw[NEVFS_INODE_SIZE]) {
    memset(raw, 0, NEVFS_INODE_SIZE);
    put_le16(raw + 0, in->mode);
    put_le16(raw + 2, in->uid);
    put_le32(raw + 4, in->size);
    put_le64(raw + 8, in->atime);
    put_le64(raw + 16, in->mtime);
    put_le64(raw + 24, in->ctime);
    put_le16(raw + 32, in->gid);
    put_le16(raw + 34, in->links_count);
    put_le32(raw + 36, in->blocks);
    put_le32(raw + 40, in->flags);
    for (uint32_t i = 0U; i < 14U; i++) {
        put_le32(raw + 44U + i * 4U, in->block[i]);
    }
    put_le32(raw + 100, in->generation);
    put_le32(raw + 104, in->change_gen);
}

static int inode_location(const NevfsFs* fs, uint32_t ino, uint32_t* group_out,
                          uint32_t* block_out, uint32_t* offset_out) {
    if (ino < 2U || ino > fs->inodes_count) return NEVFS_ERR_NOENT;
    uint32_t idx0 = ino - 1U;
    uint32_t g = idx0 / NEVFS_INODES_PER_GROUP;
    uint32_t local = idx0 % NEVFS_INODES_PER_GROUP;
    if (g >= fs->num_groups) return NEVFS_ERR_NOENT;
    uint32_t inodes_per_block = NEVFS_BLOCK_SIZE / NEVFS_INODE_SIZE;
    *group_out = g;
    *block_out = fs->groups[g].inode_table + (local / inodes_per_block);
    *offset_out = (local % inodes_per_block) * NEVFS_INODE_SIZE;
    return NEVFS_OK;
}

static int is_inode_allocated(NevfsFs* fs, uint32_t ino, int* allocated_out) {
    if (ino < 2U || ino > fs->inodes_count) {
        *allocated_out = 0;
        return NEVFS_OK;
    }
    uint32_t idx0 = ino - 1U;
    uint32_t g = idx0 / NEVFS_INODES_PER_GROUP;
    uint32_t bit = idx0 % NEVFS_INODES_PER_GROUP;
    if (g >= fs->num_groups) {
        *allocated_out = 0;
        return NEVFS_OK;
    }
    int rc;
    const uint8_t* bm = tx_read_pin(fs, fs->groups[g].inode_bitmap,
                                    fs->scratch, &rc);
    if (!bm) return rc;
    *allocated_out = (bm[bit / 8U] & (1U << (bit % 8U))) != 0;
    return NEVFS_OK;
}

int nevfs_read_inode(NevfsFs* fs, uint32_t ino, NevfsInode* out) {
    if (!fs || !fs->mounted || !out) return NEVFS_ERR_INVAL;
    uint32_t g, blk, off;
    int rc = inode_location(fs, ino, &g, &blk, &off);
    if (rc != NEVFS_OK) return rc;
    const uint8_t* page = tx_read_pin(fs, blk, fs->scratch, &rc);
    if (!page) return rc;
    decode_inode(page + off, out);
    return NEVFS_OK;
}

static uint64_t nevfs_now_sec(const NevfsFs* fs) {
    return (fs && fs->io.now_sec) ? fs->io.now_sec(fs->io.ctx) : 0;
}

static int tx_write_inode(NevfsFs* fs, uint32_t ino, const NevfsInode* in) {
    uint32_t g, blk, off;
    int rc = inode_location(fs, ino, &g, &blk, &off);
    if (rc != NEVFS_OK) return rc;
    uint8_t* page = tx_edit(fs, blk, &rc);
    if (!page) return rc;
    encode_inode(in, page + off);
    icache_invalidate_ino(fs, ino);
    return NEVFS_OK;
}

static void tx_mark_group_dirty(NevfsFs* fs, uint32_t group) {
    if (group < NEVFS_MAX_GROUPS) {
        fs->tx_dirty_groups |= (1ULL << group);
    }
}

static int bitmap_find_zero_bit(const uint8_t* bm, uint32_t start_bit,
                                uint32_t limit_bit, uint32_t* found_out) {
    if (start_bit >= limit_bit) return 0;
    uint32_t word_idx = start_bit >> 5;
    uint32_t end_word = (limit_bit + 31U) >> 5;
    uint32_t bit_in_word = start_bit & 31U;

    for (; word_idx < end_word; word_idx++) {
        uint32_t w = get_le32(bm + word_idx * 4U);
        if (bit_in_word != 0U) {
            w |= (1U << bit_in_word) - 1U;
            bit_in_word = 0U;
        }
        if (w != 0xFFFFFFFFU) {
            uint32_t bit = (word_idx << 5) + nevfs_ctz32(~w);
            if (bit < limit_bit) {
                *found_out = bit;
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

static int tx_alloc_block(NevfsFs* fs, uint32_t prefer_group, uint32_t* block_out) {
    if (fs->free_blocks == 0U) return NEVFS_ERR_NOSPC;
    uint32_t meta_blocks = 2U
        + (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U)
            / NEVFS_BLOCK_SIZE;
    for (uint32_t pass = 0U; pass < fs->num_groups; pass++) {
        uint32_t g = (prefer_group + pass) % fs->num_groups;
        if (fs->groups[g].free_blocks == 0U) continue;
        int rc;
        uint8_t* bm = tx_edit(fs, fs->groups[g].block_bitmap, &rc);
        if (!bm) return rc;
        uint32_t limit = fs->groups[g].blocks_in_group;
        uint32_t hint = fs->groups[g].next_block_bit;
        if (hint < meta_blocks || hint >= limit) hint = meta_blocks;
        uint32_t bit = 0U;
        int found = bitmap_find_zero_bit(bm, hint, limit, &bit);
        if (!found && hint > meta_blocks) {
            found = bitmap_find_zero_bit(bm, meta_blocks, hint, &bit);
        }
        if (found) {
            bm[bit >> 3] |= (uint8_t)(1U << (bit & 7U));
            fs->groups[g].free_blocks--;
            fs->free_blocks--;
            fs->groups[g].next_block_bit = (uint16_t)(bit + 1U);
            tx_mark_group_dirty(fs, g);
            *block_out = fs->first_data_block + g * NEVFS_BLOCKS_PER_GROUP + bit;
            return NEVFS_OK;
        }
    }
    return NEVFS_ERR_NOSPC;
}

static int tx_free_block(NevfsFs* fs, uint32_t block) {
    if (block < fs->first_data_block || block >= fs->blocks_count) {
        return NEVFS_ERR_INVAL;
    }
    uint32_t rel = block - fs->first_data_block;
    uint32_t g = rel / NEVFS_BLOCKS_PER_GROUP;
    uint32_t bit = rel % NEVFS_BLOCKS_PER_GROUP;
    uint32_t meta_blocks = 2U
        + (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U)
            / NEVFS_BLOCK_SIZE;
    if (g >= fs->num_groups || bit < meta_blocks
        || bit >= fs->groups[g].blocks_in_group) {
        return NEVFS_ERR_INVAL;
    }
    int rc;
    uint8_t* bm = tx_edit(fs, fs->groups[g].block_bitmap, &rc);
    if (!bm) return rc;
    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    if ((bm[bit >> 3] & mask) == 0U) return NEVFS_OK;
    bm[bit >> 3] &= (uint8_t)~mask;
    fs->groups[g].free_blocks++;
    fs->free_blocks++;
    if (bit < fs->groups[g].next_block_bit) {
        fs->groups[g].next_block_bit = (uint16_t)bit;
    }
    tx_mark_group_dirty(fs, g);
    return NEVFS_OK;
}

static int tx_alloc_inode(NevfsFs* fs, uint32_t prefer_group, uint32_t* ino_out) {
    if (fs->free_inodes == 0U) return NEVFS_ERR_NOSPC;
    for (uint32_t pass = 0U; pass < fs->num_groups; pass++) {
        uint32_t g = (prefer_group + pass) % fs->num_groups;
        if (fs->groups[g].free_inodes == 0U) continue;
        int rc;
        uint8_t* bm = tx_edit(fs, fs->groups[g].inode_bitmap, &rc);
        if (!bm) return rc;
        uint32_t start_bit = (g == 0U) ? 2U : 0U;
        uint32_t hint = fs->groups[g].next_inode_bit;
        if (hint < start_bit || hint >= NEVFS_INODES_PER_GROUP) {
            hint = start_bit;
        }
        uint32_t bit = 0U;
        int found = bitmap_find_zero_bit(bm, hint, NEVFS_INODES_PER_GROUP, &bit);
        if (!found && hint > start_bit) {
            found = bitmap_find_zero_bit(bm, start_bit, hint, &bit);
        }
        if (found) {
            bm[bit >> 3] |= (uint8_t)(1U << (bit & 7U));
            fs->groups[g].free_inodes--;
            fs->free_inodes--;
            fs->groups[g].next_inode_bit = (uint16_t)(bit + 1U);
            tx_mark_group_dirty(fs, g);
            *ino_out = g * NEVFS_INODES_PER_GROUP + bit + 1U;
            return NEVFS_OK;
        }
    }
    return NEVFS_ERR_NOSPC;
}

static int tx_free_inode_bitmap(NevfsFs* fs, uint32_t ino) {
    if (ino <= NEVFS_ROOT_INO || ino > fs->inodes_count) return NEVFS_ERR_INVAL;
    uint32_t idx0 = ino - 1U;
    uint32_t g = idx0 / NEVFS_INODES_PER_GROUP;
    uint32_t bit = idx0 % NEVFS_INODES_PER_GROUP;
    int rc;
    uint8_t* bm = tx_edit(fs, fs->groups[g].inode_bitmap, &rc);
    if (!bm) return rc;
    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    if ((bm[bit >> 3] & mask) != 0U) {
        bm[bit >> 3] &= (uint8_t)~mask;
        fs->groups[g].free_inodes++;
        fs->free_inodes++;
        if (bit < fs->groups[g].next_inode_bit) {
            fs->groups[g].next_inode_bit = (uint16_t)bit;
        }
        tx_mark_group_dirty(fs, g);
    }
    icache_invalidate_ino(fs, ino);
    return NEVFS_OK;
}

static int load_ind_cached(NevfsFs* fs, uint32_t blk) {
    if (fs->cached_ind_blk == blk && blk != 0U) return NEVFS_OK;
    int rc = tx_read(fs, blk, fs->indirect_buf);
    if (rc != NEVFS_OK) return rc;
    fs->cached_ind_blk = blk;
    return NEVFS_OK;
}

static int load_dbl_cached(NevfsFs* fs, uint32_t blk) {
    if (fs->cached_dbl_blk == blk && blk != 0U) return NEVFS_OK;
    int rc = tx_read(fs, blk, fs->dbl_buf);
    if (rc != NEVFS_OK) return rc;
    fs->cached_dbl_blk = blk;
    return NEVFS_OK;
}

static int get_file_block(NevfsFs* fs, const NevfsInode* inode, uint32_t lbn,
                          uint32_t* phys_out) {
    if (lbn < NEVFS_DIRECT_BLOCKS) {
        *phys_out = inode->block[lbn];
        return NEVFS_OK;
    }
    uint32_t idx = lbn - NEVFS_DIRECT_BLOCKS;
    if (idx < NEVFS_INDIRECT_ENTRIES) {
        if (inode->block[12] == 0U) {
            *phys_out = 0U;
            return NEVFS_OK;
        }
        int rc = load_ind_cached(fs, inode->block[12]);
        if (rc != NEVFS_OK) return rc;
        *phys_out = get_le32(fs->indirect_buf + idx * 4U);
        return NEVFS_OK;
    }
    idx -= NEVFS_INDIRECT_ENTRIES;
    uint32_t d1 = idx / NEVFS_INDIRECT_ENTRIES;
    uint32_t d2 = idx % NEVFS_INDIRECT_ENTRIES;
    if (d1 >= NEVFS_INDIRECT_ENTRIES) return NEVFS_ERR_INVAL;
    if (inode->block[13] == 0U) {
        *phys_out = 0U;
        return NEVFS_OK;
    }
    int rc = load_dbl_cached(fs, inode->block[13]);
    if (rc != NEVFS_OK) return rc;
    uint32_t single = get_le32(fs->dbl_buf + d1 * 4U);
    if (single == 0U) {
        *phys_out = 0U;
        return NEVFS_OK;
    }
    rc = load_ind_cached(fs, single);
    if (rc != NEVFS_OK) return rc;
    *phys_out = get_le32(fs->indirect_buf + d2 * 4U);
    return NEVFS_OK;
}

static int ensure_file_block(NevfsFs* fs, uint32_t ino, NevfsInode* inode,
                             uint32_t lbn, uint32_t* phys_out,
                             int* allocated_out, int zero_new) {
    uint32_t prefer_group = (ino - 1U) / NEVFS_INODES_PER_GROUP;
    int rc;
    if (allocated_out) *allocated_out = 0;

    if (lbn < NEVFS_DIRECT_BLOCKS) {
        if (inode->block[lbn] != 0U) {
            *phys_out = inode->block[lbn];
            return NEVFS_OK;
        }
        uint32_t blk = 0U;
        rc = tx_alloc_block(fs, prefer_group, &blk);
        if (rc != NEVFS_OK) return rc;
        if (zero_new) {
            rc = gc_flush_if_block_present(fs, blk);
            if (rc != NEVFS_OK) return rc;
            memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
            if (fs->io.write_block(fs->io.ctx, blk, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1U;
        }
        inode->block[lbn] = blk;
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
        *phys_out = blk;
        if (allocated_out) *allocated_out = 1;
        return NEVFS_OK;
    }

    uint32_t idx = lbn - NEVFS_DIRECT_BLOCKS;
    if (idx < NEVFS_INDIRECT_ENTRIES) {
        if (inode->block[12] == 0U) {
            uint32_t iblk = 0U;
            rc = tx_alloc_block(fs, prefer_group, &iblk);
            if (rc != NEVFS_OK) return rc;
            if (!tx_edit_zero(fs, iblk, &rc)) return rc;
            inode->block[12] = iblk;
            inode->blocks += NEVFS_SECTORS_PER_BLOCK;
        }
        const uint8_t* ind_ro = tx_read_pin(fs, inode->block[12],
                                            fs->indirect_buf, &rc);
        if (!ind_ro) return rc;
        uint32_t existing = get_le32(ind_ro + idx * 4U);
        if (existing != 0U) {
            *phys_out = existing;
            return NEVFS_OK;
        }
        uint32_t blk = 0U;
        rc = tx_alloc_block(fs, prefer_group, &blk);
        if (rc != NEVFS_OK) return rc;
        if (zero_new) {
            rc = gc_flush_if_block_present(fs, blk);
            if (rc != NEVFS_OK) return rc;
            memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
            if (fs->io.write_block(fs->io.ctx, blk, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1U;
        }
        uint8_t* ind = tx_edit(fs, inode->block[12], &rc);
        if (!ind) return rc;
        put_le32(ind + idx * 4U, blk);
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
        *phys_out = blk;
        if (allocated_out) *allocated_out = 1;
        return NEVFS_OK;
    }

    idx -= NEVFS_INDIRECT_ENTRIES;
    uint32_t d1 = idx / NEVFS_INDIRECT_ENTRIES;
    uint32_t d2 = idx % NEVFS_INDIRECT_ENTRIES;
    if (d1 >= NEVFS_INDIRECT_ENTRIES) return NEVFS_ERR_INVAL;

    if (inode->block[13] == 0U) {
        uint32_t dblk = 0U;
        rc = tx_alloc_block(fs, prefer_group, &dblk);
        if (rc != NEVFS_OK) return rc;
        if (!tx_edit_zero(fs, dblk, &rc)) return rc;
        inode->block[13] = dblk;
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
    }
    const uint8_t* dbl_ro = tx_read_pin(fs, inode->block[13], fs->dbl_buf, &rc);
    if (!dbl_ro) return rc;
    uint32_t sblk = get_le32(dbl_ro + d1 * 4U);
    if (sblk == 0U) {
        rc = tx_alloc_block(fs, prefer_group, &sblk);
        if (rc != NEVFS_OK) return rc;
        if (!tx_edit_zero(fs, sblk, &rc)) return rc;
        uint8_t* dbl = tx_edit(fs, inode->block[13], &rc);
        if (!dbl) return rc;
        put_le32(dbl + d1 * 4U, sblk);
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
    }
    const uint8_t* ind_ro = tx_read_pin(fs, sblk, fs->indirect_buf, &rc);
    if (!ind_ro) return rc;
    uint32_t existing = get_le32(ind_ro + d2 * 4U);
    if (existing != 0U) {
        *phys_out = existing;
        return NEVFS_OK;
    }
    uint32_t blk = 0U;
    rc = tx_alloc_block(fs, prefer_group, &blk);
    if (rc != NEVFS_OK) return rc;
    if (zero_new) {
        rc = gc_flush_if_block_present(fs, blk);
        if (rc != NEVFS_OK) return rc;
        memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
        if (fs->io.write_block(fs->io.ctx, blk, fs->scratch2) != 0) {
            return NEVFS_ERR_IO;
        }
        fs->tx_data_dirty = 1U;
    }
    uint8_t* ind = tx_edit(fs, sblk, &rc);
    if (!ind) return rc;
    put_le32(ind + d2 * 4U, blk);
    inode->blocks += NEVFS_SECTORS_PER_BLOCK;
    *phys_out = blk;
    if (allocated_out) *allocated_out = 1;
    return NEVFS_OK;
}

static int tx_may_overflow(const NevfsFs* fs) {
    uint32_t max_blocks = fs->journal_enabled
        ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    return fs->tx_count + tx_reserved_sb_gdt_slots(fs) + 3U >= max_blocks;
}

static int free_inode_blocks_from(NevfsFs* fs, uint32_t ino, NevfsInode* inode,
                                  uint32_t keep_blocks) {
    int rc;
    uint32_t old_blocks = (inode->size + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE;

    for (uint32_t lbn = old_blocks; lbn > keep_blocks;) {
        lbn--;
        if (tx_may_overflow(fs)) {
            rc = tx_write_inode(fs, ino, inode);
            if (rc != NEVFS_OK) return rc;
            rc = tx_commit(fs);
            if (rc != NEVFS_OK) return rc;
            tx_begin(fs);
        }
        if (lbn < NEVFS_DIRECT_BLOCKS) {
            uint32_t blk = inode->block[lbn];
            if (blk != 0U) {
                inode->block[lbn] = 0U;
                if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
                    inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
                }
                rc = tx_free_block(fs, blk);
                if (rc != NEVFS_OK) return rc;
            }
        } else if (lbn < NEVFS_DIRECT_BLOCKS + NEVFS_INDIRECT_ENTRIES) {
            uint32_t idx = lbn - NEVFS_DIRECT_BLOCKS;
            if (inode->block[12] != 0U) {
                const uint8_t* ind_ro = tx_read_pin(fs, inode->block[12],
                                                    fs->indirect_buf, &rc);
                if (!ind_ro) return rc;
                uint32_t blk = get_le32(ind_ro + idx * 4U);
                if (blk != 0U) {
                    uint8_t* ind = tx_edit(fs, inode->block[12], &rc);
                    if (!ind) return rc;
                    put_le32(ind + idx * 4U, 0U);
                    if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
                        inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
                    }
                    rc = tx_free_block(fs, blk);
                    if (rc != NEVFS_OK) return rc;
                }
            }
        } else {
            uint32_t idx = lbn - NEVFS_DIRECT_BLOCKS - NEVFS_INDIRECT_ENTRIES;
            uint32_t d1 = idx / NEVFS_INDIRECT_ENTRIES;
            uint32_t d2 = idx % NEVFS_INDIRECT_ENTRIES;
            if (d1 < NEVFS_INDIRECT_ENTRIES && inode->block[13] != 0U) {
                const uint8_t* dbl_ro = tx_read_pin(fs, inode->block[13],
                                                    fs->dbl_buf, &rc);
                if (!dbl_ro) return rc;
                uint32_t sblk = get_le32(dbl_ro + d1 * 4U);
                if (sblk != 0U) {
                    const uint8_t* ind_ro = tx_read_pin(fs, sblk,
                                                        fs->indirect_buf, &rc);
                    if (!ind_ro) return rc;
                    uint32_t blk = get_le32(ind_ro + d2 * 4U);
                    if (blk != 0U) {
                        uint8_t* ind = tx_edit(fs, sblk, &rc);
                        if (!ind) return rc;
                        put_le32(ind + d2 * 4U, 0U);
                        if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
                            inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
                        }
                        rc = tx_free_block(fs, blk);
                        if (rc != NEVFS_OK) return rc;
                    }
                    if (d2 == 0U || lbn == keep_blocks) {
                        int empty = 1;
                        const uint8_t* chk = tx_read_pin(fs, sblk,
                                                         fs->indirect_buf, &rc);
                        if (!chk) return rc;
                        for (uint32_t k = 0U; k < NEVFS_INDIRECT_ENTRIES; k++) {
                            if (get_le32(chk + k * 4U) != 0U) {
                                empty = 0;
                                break;
                            }
                        }
                        if (empty) {
                            uint8_t* dbl = tx_edit(fs, inode->block[13], &rc);
                            if (!dbl) return rc;
                            put_le32(dbl + d1 * 4U, 0U);
                            if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
                                inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
                            }
                            rc = tx_free_block(fs, sblk);
                            if (rc != NEVFS_OK) return rc;
                        }
                    }
                }
            }
        }
    }

    if (keep_blocks <= NEVFS_DIRECT_BLOCKS && inode->block[12] != 0U) {
        if (tx_may_overflow(fs)) {
            rc = tx_write_inode(fs, ino, inode);
            if (rc != NEVFS_OK) return rc;
            rc = tx_commit(fs);
            if (rc != NEVFS_OK) return rc;
            tx_begin(fs);
        }
        uint32_t iblk = inode->block[12];
        inode->block[12] = 0U;
        if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
            inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
        }
        rc = tx_free_block(fs, iblk);
        if (rc != NEVFS_OK) return rc;
    }
    if (keep_blocks <= NEVFS_DIRECT_BLOCKS + NEVFS_INDIRECT_ENTRIES
        && inode->block[13] != 0U) {
        if (tx_may_overflow(fs)) {
            rc = tx_write_inode(fs, ino, inode);
            if (rc != NEVFS_OK) return rc;
            rc = tx_commit(fs);
            if (rc != NEVFS_OK) return rc;
            tx_begin(fs);
        }
        uint32_t dblk = inode->block[13];
        inode->block[13] = 0U;
        if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
            inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
        }
        rc = tx_free_block(fs, dblk);
        if (rc != NEVFS_OK) return rc;
    }
    return NEVFS_OK;
}

static int replay_journal(NevfsFs* fs) {
    if (!fs->journal_enabled) return NEVFS_OK;
    if (fs->io.read_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0) {
        return NEVFS_ERR_IO;
    }
    int all_zero = 1;
    for (uint32_t i = 0U; i < NEVFS_BLOCK_SIZE; i++) {
        if (fs->jhdr_buf[i] != 0U) {
            all_zero = 0;
            break;
        }
    }
    if (all_zero) return NEVFS_OK;

    uint32_t magic = get_le32(fs->jhdr_buf + 0);
    uint32_t seq = get_le32(fs->jhdr_buf + 4);
    uint32_t count = get_le32(fs->jhdr_buf + 8);
    uint32_t payload_crc = get_le32(fs->jhdr_buf + 12);
    uint32_t header_crc = get_le32(fs->jhdr_buf + 16);

    put_le32(fs->jhdr_buf + 16, 0U);
    uint32_t calc_hcrc = crc32_bytes(fs->jhdr_buf, sizeof(NevfsJournalHeader));
    put_le32(fs->jhdr_buf + 16, header_crc);

    int valid = (magic == NEVFS_JOURNAL_MAGIC)
        && (header_crc == calc_hcrc)
        && (count > 0U && count <= fs->journal_max_entries);

    uint32_t targets[NEVFS_TX_MAX_BLOCKS];
    if (valid) {
        for (uint32_t i = 0U; i < count; i++) {
            targets[i] = get_le32(fs->jhdr_buf + 20U + i * 4U);
            if (targets[i] >= fs->blocks_count) {
                valid = 0;
                break;
            }
        }
    }
    if (valid) {
        // Read all journal payload blocks once into tx_data[] (avoids 2x read).
        if (io_read_blocks(fs, fs->journal_start + 1U, count,
                           &fs->tx_data[0][0], 0) != 0) {
            return NEVFS_ERR_IO;
        }
        uint32_t calc_pcrc = 0xFFFFFFFFU;
        for (uint32_t i = 0U; i < count; i++) {
            calc_pcrc = crc32_update(calc_pcrc, fs->tx_data[i],
                                     NEVFS_BLOCK_SIZE);
        }
        calc_pcrc = ~calc_pcrc;
        if (calc_pcrc != payload_crc) valid = 0;
    }

    if (valid) {
        for (uint32_t i = 0U; i < count; i++) {
            if (fs->io.write_block(fs->io.ctx, targets[i], fs->tx_data[i]) != 0) {
                return NEVFS_ERR_IO;
            }
        }
        if (fs->io.flush(fs->io.ctx) != 0) return NEVFS_ERR_IO;
        fs->journal_seq = seq;
        fs->journal_replayed = 1U;
    }

    memset(fs->jhdr_buf, 0, NEVFS_BLOCK_SIZE);
    if (fs->io.write_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0
        || fs->io.flush(fs->io.ctx) != 0) {
        return NEVFS_ERR_IO;
    }
    return NEVFS_OK;
}

int nevfs_mount(NevfsFs* fs, NevfsIo io, uint64_t total_sectors) {
    if (!fs || !io.read_block || !io.write_block || !io.flush) {
        return NEVFS_ERR_INVAL;
    }
    memset(fs, 0, sizeof(*fs));
    nevfs_cache_bump_mount(fs);
    fs->io = io;

    uint64_t total_blocks = total_sectors / NEVFS_SECTORS_PER_BLOCK;
    if (total_blocks < 16U) return NEVFS_ERR_INVAL;

    if (io.read_block(io.ctx, NEVFS_SB_BLOCK, fs->scratch) != 0) {
        return NEVFS_ERR_IO;
    }
    if (get_le32(fs->scratch + 0) != NEVFS_MAGIC
        || get_le32(fs->scratch + 4) != NEVFS_VERSION
        || get_le32(fs->scratch + 8) != NEVFS_BLOCK_SIZE
        || get_le32(fs->scratch + 32) != NEVFS_BLOCKS_PER_GROUP
        || get_le32(fs->scratch + 36) != NEVFS_INODES_PER_GROUP
        || get_le32(fs->scratch + 40) != NEVFS_INODE_SIZE) {
        return NEVFS_ERR_INVAL;
    }

    fs->blocks_count = get_le32(fs->scratch + 12);
    fs->inodes_count = get_le32(fs->scratch + 16);
    fs->free_blocks = get_le32(fs->scratch + 20);
    fs->free_inodes = get_le32(fs->scratch + 24);
    fs->first_data_block = get_le32(fs->scratch + 28);

    if (fs->blocks_count == 0U || fs->blocks_count > total_blocks
        || fs->inodes_count < 2U
        || fs->first_data_block < 3U
        || fs->first_data_block >= fs->blocks_count) {
        return NEVFS_ERR_INVAL;
    }

    uint32_t usable = fs->blocks_count - fs->first_data_block;
    fs->num_groups = (usable + NEVFS_BLOCKS_PER_GROUP - 1U)
        / NEVFS_BLOCKS_PER_GROUP;
    if (fs->num_groups == 0U || fs->num_groups > NEVFS_MAX_GROUPS
        || fs->inodes_count != fs->num_groups * NEVFS_INODES_PER_GROUP) {
        return NEVFS_ERR_INVAL;
    }

    if (fs->first_data_block >= 64U) {
        fs->journal_enabled = 1U;
        fs->journal_start = 44U;
        fs->journal_max_entries = NEVFS_TX_MAX_BLOCKS;
    } else if (fs->first_data_block >= 19U) {
        fs->journal_enabled = 1U;
        fs->journal_start = 8U;
        fs->journal_max_entries = 10U;
    }
    if (fs->journal_enabled
        && (fs->journal_start < 3U
            || fs->journal_start + 1U + fs->journal_max_entries
                   > fs->first_data_block)) {
        return NEVFS_ERR_INVAL;
    }

    if (replay_journal(fs) != NEVFS_OK) return NEVFS_ERR_IO;

    /* Re-read superblock & GDT after potential journal replay */
    if (io.read_block(io.ctx, NEVFS_SB_BLOCK, fs->scratch) != 0) {
        return NEVFS_ERR_IO;
    }
    fs->free_blocks = get_le32(fs->scratch + 20);
    fs->free_inodes = get_le32(fs->scratch + 24);

    if (io.read_block(io.ctx, NEVFS_GDT_BLOCK, fs->scratch) != 0) {
        return NEVFS_ERR_IO;
    }
    uint32_t sum_fb = 0U;
    uint32_t sum_fi = 0U;
    uint32_t itable_blocks = (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE
                              + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE;
    uint32_t meta_blocks = 2U + itable_blocks;
    for (uint32_t g = 0U; g < fs->num_groups; g++) {
        const uint8_t* bg = fs->scratch + g * 32U;
        fs->groups[g].block_bitmap = get_le32(bg + 0);
        fs->groups[g].inode_bitmap = get_le32(bg + 4);
        fs->groups[g].inode_table = get_le32(bg + 8);
        fs->groups[g].free_blocks = get_le16(bg + 12);
        fs->groups[g].free_inodes = get_le16(bg + 14);
        fs->groups[g].used_dirs = get_le16(bg + 16);
        fs->groups[g].next_block_bit = (uint16_t)meta_blocks;
        fs->groups[g].next_inode_bit = (g == 0U) ? 2U : 0U;

        uint32_t g_start = fs->first_data_block + g * NEVFS_BLOCKS_PER_GROUP;
        uint32_t rem = fs->blocks_count - g_start;
        fs->groups[g].blocks_in_group = rem < NEVFS_BLOCKS_PER_GROUP
            ? rem : NEVFS_BLOCKS_PER_GROUP;
        uint32_t g_end = g_start + fs->groups[g].blocks_in_group;
        fs->groups[g].data_start = g_start + meta_blocks;
        uint32_t bbm = fs->groups[g].block_bitmap;
        uint32_t ibm = fs->groups[g].inode_bitmap;
        uint32_t itbl = fs->groups[g].inode_table;
        if (fs->groups[g].blocks_in_group <= meta_blocks
            || bbm < g_start || bbm >= g_end
            || ibm < g_start || ibm >= g_end
            || itbl < g_start || itbl > g_end - itable_blocks
            || bbm == ibm
            || (bbm >= itbl && bbm < itbl + itable_blocks)
            || (ibm >= itbl && ibm < itbl + itable_blocks)) {
            return NEVFS_ERR_INVAL;
        }
        sum_fb += fs->groups[g].free_blocks;
        sum_fi += fs->groups[g].free_inodes;
    }
    if (sum_fb != fs->free_blocks || sum_fi != fs->free_inodes) {
        return NEVFS_ERR_INVAL;
    }

    fs->mounted = 1U;
    NevfsInode root;
    if (nevfs_read_inode(fs, NEVFS_ROOT_INO, &root) != NEVFS_OK
        || (root.mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR) {
        fs->mounted = 0U;
        return NEVFS_ERR_INVAL;
    }
    icache_put(fs, NEVFS_ROOT_INO, &root);
    return NEVFS_OK;
}

static int check_inode_fields(const NevfsInode* in, uint32_t expected_gen,
                              int expected_kind) {
    if (expected_gen != 0U && in->generation != expected_gen) {
        return NEVFS_ERR_STALE;
    }
    uint16_t fmt = in->mode & NEVFS_S_IFMT;
    if (expected_kind == NEVFS_KIND_FILE && fmt != NEVFS_S_IFREG
        && fmt != NEVFS_S_IFLNK) {
        return NEVFS_ERR_STALE;
    }
    if (expected_kind == NEVFS_KIND_DIRECTORY && fmt != NEVFS_S_IFDIR) {
        return NEVFS_ERR_STALE;
    }
    if (expected_kind == NEVFS_KIND_SYMLINK && fmt != NEVFS_S_IFLNK) {
        return NEVFS_ERR_STALE;
    }
    if (fmt != NEVFS_S_IFREG && fmt != NEVFS_S_IFDIR && fmt != NEVFS_S_IFLNK) {
        return NEVFS_ERR_STALE;
    }
    return NEVFS_OK;
}

int nevfs_validate_inode(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                         int expected_kind, NevfsInode* out) {
    if (!fs || !fs->mounted || !out) return NEVFS_ERR_INVAL;
    if (icache_lookup(fs, ino, out)) {
        return check_inode_fields(out, expected_gen, expected_kind);
    }
    int allocated = 0;
    int rc = is_inode_allocated(fs, ino, &allocated);
    if (rc != NEVFS_OK) return rc;
    if (!allocated) return NEVFS_ERR_STALE;

    rc = nevfs_read_inode(fs, ino, out);
    if (rc != NEVFS_OK) return rc;
    uint16_t fmt = out->mode & NEVFS_S_IFMT;
    if (fmt == NEVFS_S_IFREG || fmt == NEVFS_S_IFDIR || fmt == NEVFS_S_IFLNK) {
        icache_put(fs, ino, out);
    }
    return check_inode_fields(out, expected_gen, expected_kind);
}

static int nevfs_read_at_inode_internal(NevfsFs* fs, const NevfsInode* inode,
                                        uint64_t offset, uint8_t* out,
                                        uint32_t len, int nocache) {
    if (!fs || !fs->mounted || !inode) return NEVFS_ERR_INVAL;
    if (offset > inode->size || len > inode->size - offset) return NEVFS_ERR_INVAL;
    if (len == 0U) return NEVFS_OK;
    if (!out) return NEVFS_ERR_INVAL;

    uint32_t done = 0U;
    uint32_t run_phys = 0U;
    uint8_t* run_dst = NULL;
    uint32_t run_count = 0U;
    while (done < len) {
        uint64_t pos = offset + done;
        uint32_t lbn = (uint32_t)(pos / NEVFS_BLOCK_SIZE);
        uint32_t blk_off = (uint32_t)(pos % NEVFS_BLOCK_SIZE);
        uint32_t chunk = NEVFS_BLOCK_SIZE - blk_off;
        if (chunk > len - done) chunk = len - done;

        uint32_t phys = 0U;
        int rc = get_file_block(fs, inode, lbn, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys != 0U && blk_off == 0U && chunk == NEVFS_BLOCK_SIZE
            && fs->tx_count == 0U
            && (fs->io.read_blocks != NULL || fs->io.read_blocks_nocache != NULL)) {
            if (run_count > 0U && phys == run_phys + run_count
                && run_dst + (size_t)run_count * NEVFS_BLOCK_SIZE == out + done
                && run_count < 16U) {
                run_count++;
            } else {
                if (run_count > 0U
                    && io_read_blocks(fs, run_phys, run_count, run_dst,
                                      nocache) != 0) {
                    return NEVFS_ERR_IO;
                }
                run_phys = phys;
                run_dst = out + done;
                run_count = 1U;
            }
        } else {
            if (run_count > 0U) {
                if (io_read_blocks(fs, run_phys, run_count, run_dst,
                                   nocache) != 0) {
                    return NEVFS_ERR_IO;
                }
                run_count = 0U;
            }
            if (phys == 0U) {
                memset(out + done, 0, chunk);
            } else if (nocache && blk_off == 0U && chunk == NEVFS_BLOCK_SIZE
                       && fs->io.read_blocks_nocache != NULL) {
                if (fs->io.read_blocks_nocache(fs->io.ctx, phys, 1U,
                                               out + done) != 0) {
                    return NEVFS_ERR_IO;
                }
            } else {
                const uint8_t* p = tx_read_pin(fs, phys, fs->scratch, &rc);
                if (!p) return rc;
                memcpy(out + done, p + blk_off, chunk);
            }
        }
        done += chunk;
    }
    if (run_count > 0U
        && io_read_blocks(fs, run_phys, run_count, run_dst, nocache) != 0) {
        return NEVFS_ERR_IO;
    }
    return NEVFS_OK;
}

int nevfs_read_at_inode(NevfsFs* fs, const NevfsInode* inode,
                        uint64_t offset, uint8_t* out, uint32_t len) {
    return nevfs_read_at_inode_internal(fs, inode, offset, out, len, 0);
}

int nevfs_read_at_inode_nocache(NevfsFs* fs, const NevfsInode* inode,
                                uint64_t offset, uint8_t* out, uint32_t len) {
    return nevfs_read_at_inode_internal(fs, inode, offset, out, len, 1);
}

int nevfs_read_at(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                  uint64_t offset, uint8_t* out, uint32_t len) {
    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, NEVFS_KIND_FILE, &inode);
    if (rc != NEVFS_OK) return rc;
    return nevfs_read_at_inode(fs, &inode, offset, out, len);
}

int nevfs_write_at(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                   uint32_t expected_change_gen, uint64_t offset,
                   const uint8_t* data, uint32_t len,
                   uint32_t* new_change_gen_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (offset > NEVFS_MAX_FILE_SIZE || len > NEVFS_MAX_FILE_SIZE - offset) {
        return NEVFS_ERR_INVAL;
    }
    if (len > 0U && !data) return NEVFS_ERR_INVAL;

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, NEVFS_KIND_FILE, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0U && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }
    if (len == 0U) {
        if (new_change_gen_out) *new_change_gen_out = inode.change_gen;
        return NEVFS_OK;
    }

    uint32_t old_size = inode.size;
    uint8_t pre_dirty = 0U;

    /* Zero-fill partial tail if writing past current EOF within existing block */
    if (offset > old_size && (old_size % NEVFS_BLOCK_SIZE) != 0U) {
        uint32_t tail_lbn = old_size / NEVFS_BLOCK_SIZE;
        uint32_t tail_off = old_size % NEVFS_BLOCK_SIZE;
        uint32_t tail_phys = 0U;
        rc = get_file_block(fs, &inode, tail_lbn, &tail_phys);
        if (rc != NEVFS_OK) return rc;
        if (tail_phys != 0U) {
            rc = gc_flush_if_block_present(fs, tail_phys);
            if (rc != NEVFS_OK) return rc;
            if (fs->io.read_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            memset(fs->scratch2 + tail_off, 0, NEVFS_BLOCK_SIZE - tail_off);
            if (fs->io.write_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            pre_dirty = 1U;
        }
    }

    uint32_t done = 0U;
    uint32_t run_phys = 0U;
    const uint8_t* run_src = NULL;
    uint32_t run_count = 0U;
    tx_begin(fs);
    fs->tx_data_dirty = pre_dirty;
    uint32_t tx_limit = fs->journal_enabled
        ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    while (done < len) {
        if (fs->tx_count + tx_reserved_sb_gdt_slots(fs) + 5U > tx_limit) {
            if (run_count > 0U) {
                if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                fs->tx_data_dirty = 1U;
                run_count = 0U;
            }
            rc = tx_write_inode(fs, ino, &inode);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            rc = tx_commit(fs);
            if (rc != NEVFS_OK) return rc;
            tx_begin(fs);
        }
        uint64_t pos = offset + done;
        uint32_t lbn = (uint32_t)(pos / NEVFS_BLOCK_SIZE);
        uint32_t blk_off = (uint32_t)(pos % NEVFS_BLOCK_SIZE);
        uint32_t chunk = NEVFS_BLOCK_SIZE - blk_off;
        if (chunk > len - done) chunk = len - done;

        // Single lookup-or-allocate eliminates double indirect block reads.
        uint32_t phys = 0U;
        int newly_alloc = 0;
        rc = ensure_file_block(fs, ino, &inode, lbn, &phys, &newly_alloc, 0);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        rc = gc_flush_if_block_present(fs, phys);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        if (chunk < NEVFS_BLOCK_SIZE) {
            if (newly_alloc) {
                memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
            } else if (fs->io.read_block(fs->io.ctx, phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
        }
        if (blk_off == 0U && chunk == NEVFS_BLOCK_SIZE) {
            if (run_count > 0U && phys == run_phys + run_count
                && run_src + (size_t)run_count * NEVFS_BLOCK_SIZE == data + done
                && run_count < 16U) {
                run_count++;
            } else {
                if (run_count > 0U) {
                    if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
                        tx_abort(fs);
                        return NEVFS_ERR_IO;
                    }
                    fs->tx_data_dirty = 1U;
                }
                run_phys = phys;
                run_src = data + done;
                run_count = 1U;
            }
        } else {
            if (run_count > 0U) {
                if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                fs->tx_data_dirty = 1U;
                run_count = 0U;
            }
            memcpy(fs->scratch2 + blk_off, data + done, chunk);
            if (fs->io.write_block(fs->io.ctx, phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1U;
        }

        uint64_t written_end = pos + chunk;
        if (written_end > inode.size) inode.size = (uint32_t)written_end;

        done += chunk;
    }
    if (run_count > 0U) {
        if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
            tx_abort(fs);
            return NEVFS_ERR_IO;
        }
        fs->tx_data_dirty = 1U;
    }

    uint64_t now = nevfs_now_sec(fs);
    if (now != 0ULL) {
        inode.mtime = now;
        inode.ctime = now;
    }
    inode.change_gen++;
    if (inode.change_gen == 0U) inode.change_gen = 1U;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

    icache_put(fs, ino, &inode);
    if (new_change_gen_out) *new_change_gen_out = inode.change_gen;
    return NEVFS_OK;
}

int nevfs_resize(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                 uint32_t expected_change_gen, uint64_t new_size) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (new_size > NEVFS_MAX_FILE_SIZE) return NEVFS_ERR_INVAL;

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, NEVFS_KIND_FILE, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0U && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }
    if (new_size == inode.size) return NEVFS_OK;

    tx_begin(fs);
    if (new_size < inode.size) {
        uint32_t keep_blocks = (uint32_t)((new_size + NEVFS_BLOCK_SIZE - 1U)
                                          / NEVFS_BLOCK_SIZE);
        rc = free_inode_blocks_from(fs, ino, &inode, keep_blocks);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        if ((new_size % NEVFS_BLOCK_SIZE) != 0U) {
            uint32_t last_lbn = (uint32_t)(new_size / NEVFS_BLOCK_SIZE);
            uint32_t last_off = (uint32_t)(new_size % NEVFS_BLOCK_SIZE);
            uint32_t last_phys = 0U;
            rc = get_file_block(fs, &inode, last_lbn, &last_phys);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            if (last_phys != 0U) {
                rc = gc_flush_if_block_present(fs, last_phys);
                if (rc != NEVFS_OK) {
                    tx_abort(fs);
                    return rc;
                }
                if (fs->io.read_block(fs->io.ctx, last_phys, fs->scratch2) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                memset(fs->scratch2 + last_off, 0, NEVFS_BLOCK_SIZE - last_off);
                if (fs->io.write_block(fs->io.ctx, last_phys, fs->scratch2) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                fs->tx_data_dirty = 1U;
            }
        }
    } else if ((inode.size % NEVFS_BLOCK_SIZE) != 0U) {
        uint32_t tail_lbn = inode.size / NEVFS_BLOCK_SIZE;
        uint32_t tail_off = inode.size % NEVFS_BLOCK_SIZE;
        uint32_t tail_phys = 0U;
        rc = get_file_block(fs, &inode, tail_lbn, &tail_phys);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        if (tail_phys != 0U) {
            rc = gc_flush_if_block_present(fs, tail_phys);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            if (fs->io.read_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
            memset(fs->scratch2 + tail_off, 0, NEVFS_BLOCK_SIZE - tail_off);
            if (fs->io.write_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1U;
        }
    }

    uint64_t now = nevfs_now_sec(fs);
    if (now != 0ULL) {
        inode.mtime = now;
        inode.ctime = now;
    }
    inode.size = (uint32_t)new_size;
    inode.change_gen++;
    if (inode.change_gen == 0U) inode.change_gen = 1U;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    rc = tx_commit(fs);
    if (rc == NEVFS_OK) icache_put(fs, ino, &inode);
    return rc;
}

int nevfs_set_metadata(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                       uint32_t expected_change_gen,
                       int set_mode, uint32_t mode,
                       int set_uid, uint32_t uid,
                       int set_gid, uint32_t gid,
                       int set_mtime, uint64_t mtime_sec) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if ((set_mode && (mode & ~0777U) != 0U)
        || (set_uid && uid > UINT16_MAX)
        || (set_gid && gid > UINT16_MAX)) {
        return NEVFS_ERR_INVAL;
    }

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, 0, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0U && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }

    tx_begin(fs);
    if (set_mode) {
        inode.mode = (uint16_t)((inode.mode & NEVFS_S_IFMT) | (mode & 0777U));
    }
    if (set_uid) inode.uid = (uint16_t)uid;
    if (set_gid) inode.gid = (uint16_t)gid;
    if (set_mtime) inode.mtime = mtime_sec;
    uint64_t now = nevfs_now_sec(fs);
    if (now != 0ULL) inode.ctime = now;
    else if (set_mtime) inode.ctime = mtime_sec;
    inode.change_gen++;
    if (inode.change_gen == 0U) inode.change_gen = 1U;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    rc = tx_commit(fs);
    if (rc == NEVFS_OK) icache_put(fs, ino, &inode);
    return rc;
}

int nevfs_set_mode(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                   uint32_t expected_change_gen, uint32_t mode) {
    return nevfs_set_metadata(fs, ino, expected_gen, expected_change_gen,
                              1, mode, 0, 0, 0, 0, 0, 0);
}

int nevfs_set_mtime(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                    uint32_t expected_change_gen, uint64_t mtime_sec) {
    return nevfs_set_metadata(fs, ino, expected_gen, expected_change_gen,
                              0, 0, 0, 0, 0, 0, 1, mtime_sec);
}

int nevfs_set_owner(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                    uint32_t expected_change_gen, uint32_t uid, int set_uid,
                    uint32_t gid, int set_gid) {
    return nevfs_set_metadata(fs, ino, expected_gen, expected_change_gen,
                              0, 0, set_uid, uid, set_gid, gid, 0, 0);
}

static int dir_find_entry(NevfsFs* fs, const NevfsInode* dir_inode,
                          const uint8_t* name, uint16_t name_len,
                          uint32_t* blk_out, uint32_t* lbn_out,
                          uint32_t* off_out, uint32_t* prev_off_out,
                          uint32_t* child_ino_out, uint8_t* file_type_out) {
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    for (uint32_t b = 0U; b < dir_blocks; b++) {
        uint32_t phys = 0U;
        int rc = get_file_block(fs, dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0U) continue;
        const uint8_t* page = tx_read_pin(fs, phys, fs->scratch, &rc);
        if (!page) return rc;

        uint32_t prev = UINT32_MAX;
        for (uint32_t off = 0U; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(page + off);
            uint16_t rec = get_le16(page + off + 4);
            uint8_t nlen = page[off + 6];
            uint8_t ftype = page[off + 7];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (e_ino != 0U && nlen == name_len
                && memcmp(page + off + 8U, name, name_len) == 0) {
                if (blk_out) *blk_out = phys;
                if (lbn_out) *lbn_out = b;
                if (off_out) *off_out = off;
                if (prev_off_out) *prev_off_out = prev;
                if (child_ino_out) *child_ino_out = e_ino;
                if (file_type_out) *file_type_out = ftype;
                return NEVFS_OK;
            }
            prev = off;
            off += rec;
        }
    }
    return NEVFS_ERR_NOENT;
}

typedef struct {
    int found;
    int split;
    uint32_t phys;
    uint32_t lbn;
    uint32_t off;
    uint16_t rec;
    uint16_t actual;
} NevfsDirHole;

// Single-pass duplicate check + free-slot discovery for directory creates.
static int dir_scan_for_create(NevfsFs* fs, const NevfsInode* dir_inode,
                               const uint8_t* name, uint16_t name_len,
                               uint16_t needed, NevfsDirHole* hole_out) {
    hole_out->found = 0;
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    for (uint32_t b = 0U; b < dir_blocks; b++) {
        uint32_t phys = 0U;
        int rc = get_file_block(fs, dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0U) continue;
        const uint8_t* page = tx_read_pin(fs, phys, fs->scratch, &rc);
        if (!page) return rc;

        for (uint32_t off = 0U; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(page + off);
            uint16_t rec = get_le16(page + off + 4);
            uint8_t nlen = page[off + 6];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (e_ino != 0U && nlen == name_len
                && memcmp(page + off + 8U, name, name_len) == 0) {
                return NEVFS_ERR_EXIST;
            }
            if (!hole_out->found) {
                if (e_ino == 0U && rec >= needed) {
                    *hole_out = (NevfsDirHole){
                        .found = 1,
                        .split = 0,
                        .phys = phys,
                        .lbn = b,
                        .off = off,
                        .rec = rec,
                        .actual = 0U,
                    };
                } else if (e_ino != 0U) {
                    uint16_t actual = dir_rec_len(nlen);
                    if (rec >= actual + needed) {
                        *hole_out = (NevfsDirHole){
                            .found = 1,
                            .split = 1,
                            .phys = phys,
                            .lbn = b,
                            .off = off,
                            .rec = rec,
                            .actual = actual,
                        };
                    }
                }
            }
            off += rec;
        }
    }
    return NEVFS_OK;
}

static int dir_is_empty(NevfsFs* fs, const NevfsInode* dir_inode, int* empty_out) {
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    for (uint32_t b = 0U; b < dir_blocks; b++) {
        uint32_t phys = 0U;
        int rc = get_file_block(fs, dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0U) continue;
        const uint8_t* page = tx_read_pin(fs, phys, fs->scratch, &rc);
        if (!page) return rc;
        for (uint32_t off = 0U; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(page + off);
            uint16_t rec = get_le16(page + off + 4);
            uint8_t nlen = page[off + 6];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (e_ino != 0U) {
                const uint8_t* nm = page + off + 8U;
                int dot = (nlen == 1U && nm[0] == '.');
                int dotdot = (nlen == 2U && nm[0] == '.' && nm[1] == '.');
                if (!dot && !dotdot) {
                    *empty_out = 0;
                    return NEVFS_OK;
                }
            }
            off += rec;
        }
    }
    *empty_out = 1;
    return NEVFS_OK;
}

static int tx_dir_insert_hole(NevfsFs* fs, uint32_t dir_ino,
                              NevfsInode* dir_inode,
                              const NevfsDirHole* hole,
                              uint32_t child_ino, const uint8_t* name,
                              uint16_t name_len, uint8_t file_type) {
    int rc;
    if (hole && hole->found) {
        uint8_t* blk = tx_edit(fs, hole->phys, &rc);
        if (!blk) return rc;
        if (!hole->split) {
            put_le32(blk + hole->off, child_ino);
            put_le16(blk + hole->off + 4, hole->rec);
            blk[hole->off + 6] = (uint8_t)name_len;
            blk[hole->off + 7] = file_type;
            memcpy(blk + hole->off + 8U, name, name_len);
        } else {
            put_le16(blk + hole->off + 4, hole->actual);
            uint32_t new_off = hole->off + hole->actual;
            uint16_t new_rec = (uint16_t)(hole->rec - hole->actual);
            put_le32(blk + new_off, child_ino);
            put_le16(blk + new_off + 4, new_rec);
            blk[new_off + 6] = (uint8_t)name_len;
            blk[new_off + 7] = file_type;
            memcpy(blk + new_off + 8U, name, name_len);
        }
        dir_hint_set(fs, dir_ino, hole->lbn);
        return NEVFS_OK;
    }

    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    uint32_t new_blk = 0U;
    rc = ensure_file_block(fs, dir_ino, dir_inode, dir_blocks, &new_blk, NULL, 0);
    if (rc != NEVFS_OK) return rc;
    uint8_t* blk = tx_edit_zero(fs, new_blk, &rc);
    if (!blk) return rc;
    put_le32(blk + 0, child_ino);
    put_le16(blk + 4, NEVFS_BLOCK_SIZE);
    blk[6] = (uint8_t)name_len;
    blk[7] = file_type;
    memcpy(blk + 8U, name, name_len);
    dir_inode->size += NEVFS_BLOCK_SIZE;
    dir_hint_set(fs, dir_ino, dir_blocks);
    return NEVFS_OK;
}

static int tx_dir_add_entry(NevfsFs* fs, uint32_t dir_ino, NevfsInode* dir_inode,
                            uint32_t child_ino, const uint8_t* name,
                            uint16_t name_len, uint8_t file_type) {
    uint16_t needed = dir_rec_len((uint8_t)name_len);
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    uint32_t start_b = dir_hint_get(fs, dir_ino);
    if (start_b >= dir_blocks) start_b = 0U;
    int rc;

    for (uint32_t pass = 0U; pass < 2U; pass++) {
        uint32_t b_lo = (pass == 0U) ? start_b : 0U;
        uint32_t b_hi = (pass == 0U) ? dir_blocks : start_b;
        for (uint32_t b = b_lo; b < b_hi; b++) {
            uint32_t phys = 0U;
            rc = get_file_block(fs, dir_inode, b, &phys);
            if (rc != NEVFS_OK) return rc;
            if (phys == 0U) continue;
            const uint8_t* page = tx_read_pin(fs, phys, fs->scratch, &rc);
            if (!page) return rc;

            for (uint32_t off = 0U; off + 8U <= NEVFS_BLOCK_SIZE;) {
                uint32_t e_ino = get_le32(page + off);
                uint16_t rec = get_le16(page + off + 4);
                uint8_t nlen = page[off + 6];
                if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                    return NEVFS_ERR_IO;
                }
                if (e_ino == 0U && rec >= needed) {
                    NevfsDirHole h = { 1, 0, phys, b, off, rec, 0U };
                    return tx_dir_insert_hole(fs, dir_ino, dir_inode, &h,
                                              child_ino, name, name_len,
                                              file_type);
                }
                uint16_t actual = dir_rec_len(nlen);
                if (e_ino != 0U && rec >= actual + needed) {
                    NevfsDirHole h = { 1, 1, phys, b, off, rec, actual };
                    return tx_dir_insert_hole(fs, dir_ino, dir_inode, &h,
                                              child_ino, name, name_len,
                                              file_type);
                }
                off += rec;
            }
        }
    }
    return tx_dir_insert_hole(fs, dir_ino, dir_inode, NULL,
                              child_ino, name, name_len, file_type);
}

static int tx_dir_remove_at(NevfsFs* fs, uint32_t phys, uint32_t off,
                            uint32_t prev_off) {
    int rc;
    uint8_t* blk = tx_edit(fs, phys, &rc);
    if (!blk) return rc;
    uint16_t rec = get_le16(blk + off + 4);
    if (prev_off != UINT32_MAX) {
        uint16_t prev_rec = get_le16(blk + prev_off + 4);
        put_le16(blk + prev_off + 4, (uint16_t)(prev_rec + rec));
    } else {
        put_le32(blk + off, 0U);
        blk[off + 6] = 0U;
        blk[off + 7] = 0U;
    }
    return NEVFS_OK;
}

int nevfs_dir_lookup_inode(NevfsFs* fs, uint32_t dir_ino,
                           const NevfsInode* dir_inode,
                           const uint8_t* name, uint16_t name_len,
                           uint32_t* child_ino_out,
                           NevfsInode* child_inode_out) {
    if (!fs || !fs->mounted || !dir_inode || !name
        || name_len == 0U || name_len > NEVFS_NAME_MAX) {
        return NEVFS_ERR_INVAL;
    }
    uint32_t child_ino = 0U;
    if (!dcache_lookup(fs, dir_ino, dir_inode->generation,
                       name, name_len, &child_ino)) {
        int rc = dir_find_entry(fs, dir_inode, name, name_len, NULL, NULL, NULL,
                                NULL, &child_ino, NULL);
        if (rc == NEVFS_OK) {
            dcache_put(fs, dir_ino, dir_inode->generation,
                       name, name_len, child_ino);
        } else if (rc == NEVFS_ERR_NOENT) {
            dcache_put(fs, dir_ino, dir_inode->generation,
                       name, name_len, 0U);
        }
        if (rc != NEVFS_OK) return rc;
    } else if (child_ino == 0U) {
        return NEVFS_ERR_NOENT;
    }
    if (child_ino_out) *child_ino_out = child_ino;
    if (child_inode_out) {
        int rc = nevfs_validate_inode(fs, child_ino, 0U, 0, child_inode_out);
        if (rc != NEVFS_OK) return rc;
    }
    return NEVFS_OK;
}

int nevfs_dir_lookup(NevfsFs* fs, uint32_t dir_ino, uint32_t expected_dir_gen,
                     const uint8_t* name, uint16_t name_len,
                     uint32_t* child_ino_out, NevfsInode* child_inode_out) {
    if (!fs || !fs->mounted || !name
        || name_len == 0U || name_len > NEVFS_NAME_MAX) {
        return NEVFS_ERR_INVAL;
    }
    NevfsInode dir_inode;
    int rc = nevfs_validate_inode(fs, dir_ino, expected_dir_gen,
                                  NEVFS_KIND_DIRECTORY, &dir_inode);
    if (rc != NEVFS_OK) return rc;
    return nevfs_dir_lookup_inode(fs, dir_ino, &dir_inode, name, name_len,
                                  child_ino_out, child_inode_out);
}

int nevfs_dir_enumerate(NevfsFs* fs, uint32_t dir_ino,
                        uint32_t expected_dir_gen, uint64_t start_cookie,
                        NevfsEnumCb cb, void* cb_ctx,
                        uint64_t* next_cookie_out) {
    if (!fs || !fs->mounted || !cb) return NEVFS_ERR_INVAL;
    NevfsInode dir_inode;
    int rc = nevfs_validate_inode(fs, dir_ino, expected_dir_gen,
                                  NEVFS_KIND_DIRECTORY, &dir_inode);
    if (rc != NEVFS_OK) return rc;

    if (next_cookie_out) *next_cookie_out = 0ULL;
    uint32_t dir_blocks = dir_inode.size / NEVFS_BLOCK_SIZE;
    uint64_t start_blk = start_cookie / NEVFS_BLOCK_SIZE;
    uint32_t start_off = (uint32_t)(start_cookie % NEVFS_BLOCK_SIZE);
    if (start_blk >= dir_blocks) {
        return NEVFS_OK;
    }

    uint32_t cached_itbl_blk = 0U;
    for (uint32_t b = (uint32_t)start_blk; b < dir_blocks; b++) {
        uint32_t phys = 0U;
        rc = get_file_block(fs, &dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0U) {
            start_off = 0U;
            continue;
        }
        rc = tx_read(fs, phys, fs->scratch2);
        if (rc != NEVFS_OK) return rc;

        for (uint32_t off = 0U; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(fs->scratch2 + off);
            uint16_t rec = get_le16(fs->scratch2 + off + 4);
            uint8_t nlen = fs->scratch2[off + 6];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (off >= start_off && e_ino != 0U) {
                const uint8_t* nm = fs->scratch2 + off + 8U;
                int dot = (nlen == 1U && nm[0] == '.');
                int dotdot = (nlen == 2U && nm[0] == '.' && nm[1] == '.');
                if (!dot && !dotdot) {
                    NevfsInode child;
                    if (!icache_lookup(fs, e_ino, &child)) {
                        uint32_t ig, iblk, ioff;
                        rc = inode_location(fs, e_ino, &ig, &iblk, &ioff);
                        if (rc != NEVFS_OK) return rc;
                        if (iblk != cached_itbl_blk) {
                            rc = tx_read(fs, iblk, fs->scratch);
                            if (rc != NEVFS_OK) return rc;
                            cached_itbl_blk = iblk;
                        }
                        decode_inode(fs->scratch + ioff, &child);
                        uint16_t cfmt0 = child.mode & NEVFS_S_IFMT;
                        if (cfmt0 == NEVFS_S_IFREG || cfmt0 == NEVFS_S_IFDIR
                            || cfmt0 == NEVFS_S_IFLNK) {
                            icache_put(fs, e_ino, &child);
                        }
                    }
                    uint16_t cfmt = child.mode & NEVFS_S_IFMT;
                    uint8_t kind = cfmt == NEVFS_S_IFDIR ? NEVFS_KIND_DIRECTORY
                        : cfmt == NEVFS_S_IFLNK ? NEVFS_KIND_SYMLINK
                        : NEVFS_KIND_FILE;
                    uint64_t entry_cookie = (uint64_t)b * NEVFS_BLOCK_SIZE + off;
                    uint64_t after_cookie = entry_cookie + rec;
                    if (cb(cb_ctx, e_ino, kind, child.mode & 0777U, child.size,
                           child.generation, nm, nlen, after_cookie) != 0) {
                        if (next_cookie_out) *next_cookie_out = entry_cookie;
                        return NEVFS_OK;
                    }
                }
            }
            off += rec;
        }
        start_off = 0U;
    }
    if (next_cookie_out) *next_cookie_out = 0ULL;
    return NEVFS_OK;
}

int nevfs_dir_create_owned(NevfsFs* fs, uint32_t parent_ino,
                           uint32_t expected_parent_gen, const uint8_t* name,
                           uint16_t name_len, uint16_t kind, uint32_t mode,
                           uint16_t uid, uint16_t gid,
                           uint32_t* new_ino_out, NevfsInode* new_inode_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(name, name_len) || (mode & ~0777U) != 0U
        || (kind != NEVFS_KIND_FILE && kind != NEVFS_KIND_DIRECTORY
            && kind != NEVFS_KIND_SYMLINK)) {
        return NEVFS_ERR_INVAL;
    }

    NevfsInode parent;
    int rc = nevfs_validate_inode(fs, parent_ino, expected_parent_gen,
                                  NEVFS_KIND_DIRECTORY, &parent);
    if (rc != NEVFS_OK) return rc;
    if (kind == NEVFS_KIND_DIRECTORY && parent.links_count >= NEVFS_LINK_MAX) {
        return NEVFS_ERR_NOSPC;
    }

    uint32_t cached_ino = 0U;
    if (dcache_lookup(fs, parent_ino, parent.generation,
                      name, name_len, &cached_ino)
        && cached_ino != 0U) {
        return NEVFS_ERR_EXIST;
    }

    NevfsDirHole hole;
    uint16_t needed = dir_rec_len((uint8_t)name_len);
    rc = dir_scan_for_create(fs, &parent, name, name_len, needed, &hole);
    if (rc != NEVFS_OK) return rc;

    tx_begin(fs);
    uint32_t prefer_group = (parent_ino - 1U) / NEVFS_INODES_PER_GROUP;
    uint32_t new_ino = 0U;
    rc = tx_alloc_inode(fs, prefer_group, &new_ino);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    NevfsInode prev_on_disk;
    rc = nevfs_read_inode(fs, new_ino, &prev_on_disk);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    uint32_t next_gen = prev_on_disk.generation + 1U;
    if (next_gen == 0U) next_gen = 1U;

    uint64_t now = nevfs_now_sec(fs);
    NevfsInode child;
    memset(&child, 0, sizeof(child));
    uint16_t fmt = kind == NEVFS_KIND_DIRECTORY ? NEVFS_S_IFDIR
        : kind == NEVFS_KIND_SYMLINK ? NEVFS_S_IFLNK : NEVFS_S_IFREG;
    child.mode = (uint16_t)(fmt | (mode & 0777U));
    child.uid = uid;
    child.gid = gid;
    child.atime = now;
    child.mtime = now;
    child.ctime = now;
    child.links_count = (kind == NEVFS_KIND_DIRECTORY) ? 2U : 1U;
    child.generation = next_gen;
    child.change_gen = 1U;

    if (kind == NEVFS_KIND_DIRECTORY) {
        uint32_t dir_blk = 0U;
        rc = tx_alloc_block(fs, (new_ino - 1U) / NEVFS_INODES_PER_GROUP,
                            &dir_blk);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        uint8_t* blk = tx_edit_zero(fs, dir_blk, &rc);
        if (!blk) {
            tx_abort(fs);
            return rc;
        }
        put_le32(blk + 0, new_ino);
        put_le16(blk + 4, 12U);
        blk[6] = 1U;
        blk[7] = 2U;
        blk[8] = '.';
        put_le32(blk + 12, parent_ino);
        put_le16(blk + 16, NEVFS_BLOCK_SIZE - 12U);
        blk[18] = 2U;
        blk[19] = 2U;
        blk[20] = '.';
        blk[21] = '.';

        child.size = NEVFS_BLOCK_SIZE;
        child.blocks = NEVFS_SECTORS_PER_BLOCK;
        child.block[0] = dir_blk;

        uint32_t cg = (new_ino - 1U) / NEVFS_INODES_PER_GROUP;
        fs->groups[cg].used_dirs++;
        tx_mark_group_dirty(fs, cg);
        parent.links_count++;
    }

    rc = tx_write_inode(fs, new_ino, &child);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    uint8_t ftype = kind == NEVFS_KIND_DIRECTORY ? 2U
        : kind == NEVFS_KIND_SYMLINK ? 7U : 1U;
    rc = tx_dir_insert_hole(fs, parent_ino, &parent, &hole, new_ino,
                            name, name_len, ftype);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (now != 0ULL) {
        parent.mtime = now;
        parent.ctime = now;
    }
    parent.change_gen++;
    if (parent.change_gen == 0U) parent.change_gen = 1U;
    rc = tx_write_inode(fs, parent_ino, &parent);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

    icache_put(fs, parent_ino, &parent);
    icache_put(fs, new_ino, &child);
    dcache_put(fs, parent_ino, parent.generation, name, name_len, new_ino);
    if (new_ino_out) *new_ino_out = new_ino;
    if (new_inode_out) *new_inode_out = child;
    return NEVFS_OK;
}

int nevfs_dir_create(NevfsFs* fs, uint32_t parent_ino,
                     uint32_t expected_parent_gen, const uint8_t* name,
                     uint16_t name_len, uint16_t kind, uint32_t mode,
                     uint32_t* new_ino_out, NevfsInode* new_inode_out) {
    return nevfs_dir_create_owned(
        fs, parent_ino, expected_parent_gen, name, name_len, kind, mode,
        0U, 0U, new_ino_out, new_inode_out);
}

int nevfs_dir_symlink_owned(NevfsFs* fs, uint32_t parent_ino,
                            uint32_t expected_parent_gen, const uint8_t* name,
                            uint16_t name_len, const uint8_t* target,
                            uint16_t target_len, uint32_t mode,
                            uint16_t uid, uint16_t gid,
                            uint32_t* new_ino_out, NevfsInode* new_inode_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(name, name_len) || !target || target_len == 0U
        || target_len > NEVFS_BLOCK_SIZE || (mode & ~0777U) != 0U) {
        return NEVFS_ERR_INVAL;
    }
    for (uint16_t i = 0U; i < target_len; i++) {
        if (target[i] == 0U) return NEVFS_ERR_INVAL;
    }

    NevfsInode parent;
    int rc = nevfs_validate_inode(fs, parent_ino, expected_parent_gen,
                                  NEVFS_KIND_DIRECTORY, &parent);
    if (rc != NEVFS_OK) return rc;

    uint32_t cached_ino = 0U;
    if (dcache_lookup(fs, parent_ino, parent.generation,
                      name, name_len, &cached_ino)
        && cached_ino != 0U) {
        return NEVFS_ERR_EXIST;
    }

    NevfsDirHole hole;
    uint16_t needed = dir_rec_len((uint8_t)name_len);
    rc = dir_scan_for_create(fs, &parent, name, name_len, needed, &hole);
    if (rc != NEVFS_OK) return rc;

    tx_begin(fs);
    uint32_t prefer_group = (parent_ino - 1U) / NEVFS_INODES_PER_GROUP;
    uint32_t new_ino = 0U;
    rc = tx_alloc_inode(fs, prefer_group, &new_ino);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    NevfsInode prev_on_disk;
    rc = nevfs_read_inode(fs, new_ino, &prev_on_disk);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    uint32_t next_gen = prev_on_disk.generation + 1U;
    if (next_gen == 0U) next_gen = 1U;

    uint32_t sym_blk = 0U;
    rc = tx_alloc_block(fs, (new_ino - 1U) / NEVFS_INODES_PER_GROUP, &sym_blk);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    uint8_t* blk = tx_edit_zero(fs, sym_blk, &rc);
    if (!blk) {
        tx_abort(fs);
        return rc;
    }
    memcpy(blk, target, target_len);

    uint64_t now = nevfs_now_sec(fs);
    NevfsInode child;
    memset(&child, 0, sizeof(child));
    child.mode = (uint16_t)(NEVFS_S_IFLNK | (mode & 0777U));
    child.uid = uid;
    child.gid = gid;
    child.size = target_len;
    child.atime = now;
    child.mtime = now;
    child.ctime = now;
    child.links_count = 1U;
    child.blocks = NEVFS_SECTORS_PER_BLOCK;
    child.block[0] = sym_blk;
    child.generation = next_gen;
    child.change_gen = 1U;

    rc = tx_write_inode(fs, new_ino, &child);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    rc = tx_dir_insert_hole(fs, parent_ino, &parent, &hole, new_ino,
                            name, name_len, 7U);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (now != 0ULL) {
        parent.mtime = now;
        parent.ctime = now;
    }
    parent.change_gen++;
    if (parent.change_gen == 0U) parent.change_gen = 1U;
    rc = tx_write_inode(fs, parent_ino, &parent);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

    icache_put(fs, parent_ino, &parent);
    icache_put(fs, new_ino, &child);
    dcache_put(fs, parent_ino, parent.generation, name, name_len, new_ino);
    if (new_ino_out) *new_ino_out = new_ino;
    if (new_inode_out) *new_inode_out = child;
    return NEVFS_OK;
}

static int tx_destroy_inode(NevfsFs* fs, uint32_t ino, NevfsInode* inode) {
    int is_dir = (inode->mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR;
    int rc = free_inode_blocks_from(fs, ino, inode, 0U);
    if (rc != NEVFS_OK) return rc;
    inode->size = 0U;
    inode->links_count = 0U;
    inode->generation++;
    if (inode->generation == 0U) inode->generation = 1U;
    inode->change_gen++;
    if (inode->change_gen == 0U) inode->change_gen = 1U;
    rc = tx_write_inode(fs, ino, inode);
    if (rc != NEVFS_OK) return rc;
    if (is_dir) {
        uint32_t g = (ino - 1U) / NEVFS_INODES_PER_GROUP;
        if (fs->groups[g].used_dirs > 0U) fs->groups[g].used_dirs--;
        tx_mark_group_dirty(fs, g);
    }
    return tx_free_inode_bitmap(fs, ino);
}

static int nevfs_dir_remove_impl(NevfsFs* fs, uint32_t parent_ino,
                                 uint32_t expected_parent_gen,
                                 const uint8_t* name, uint16_t name_len,
                                 uint16_t expected_kind,
                                 int force_defer,
                                 NevfsCheckOpenCb check_open, void* check_ctx,
                                 uint32_t* orphan_ino_out,
                                 uint32_t* orphan_gen_out,
                                 uint32_t* freed_ino_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(name, name_len)) return NEVFS_ERR_INVAL;
    if (freed_ino_out) *freed_ino_out = 0U;
    if (orphan_ino_out) *orphan_ino_out = 0U;
    if (orphan_gen_out) *orphan_gen_out = 0U;

    NevfsInode parent;
    int rc = nevfs_validate_inode(fs, parent_ino, expected_parent_gen,
                                  NEVFS_KIND_DIRECTORY, &parent);
    if (rc != NEVFS_OK) return rc;

    uint32_t blk = 0U, lbn = 0U, off = 0U, prev_off = 0U, child_ino = 0U;
    rc = dir_find_entry(fs, &parent, name, name_len, &blk, &lbn, &off,
                        &prev_off, &child_ino, NULL);
    if (rc != NEVFS_OK) return rc;

    NevfsInode child;
    rc = nevfs_validate_inode(fs, child_ino, 0U, 0, &child);
    if (rc != NEVFS_OK) return rc;

    uint16_t child_fmt = child.mode & NEVFS_S_IFMT;
    uint16_t child_kind = child_fmt == NEVFS_S_IFDIR ? NEVFS_KIND_DIRECTORY
        : child_fmt == NEVFS_S_IFLNK ? NEVFS_KIND_SYMLINK : NEVFS_KIND_FILE;
    if (expected_kind != 0U && child_kind != expected_kind
        && !(expected_kind == NEVFS_KIND_FILE
             && child_kind == NEVFS_KIND_SYMLINK)) {
        return NEVFS_ERR_INVAL;
    }

    if (child_kind == NEVFS_KIND_DIRECTORY) {
        if (child_ino == NEVFS_ROOT_INO) return NEVFS_ERR_BUSY;
        int empty = 0;
        rc = dir_is_empty(fs, &child, &empty);
        if (rc != NEVFS_OK) return rc;
        if (!empty) return NEVFS_ERR_BUSY;
    }

    int defer_destroy = force_defer;
    if (!defer_destroy && check_open && child_kind != NEVFS_KIND_DIRECTORY
        && child.links_count <= 1U) {
        defer_destroy = check_open(check_ctx, child_ino, child.generation);
    }

    tx_begin(fs);
    rc = tx_dir_remove_at(fs, blk, off, prev_off);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (child_kind == NEVFS_KIND_DIRECTORY && parent.links_count > 0U) {
        parent.links_count--;
    }
    uint64_t now = nevfs_now_sec(fs);
    if (now != 0ULL) {
        parent.mtime = now;
        parent.ctime = now;
    }
    parent.change_gen++;
    if (parent.change_gen == 0U) parent.change_gen = 1U;
    rc = tx_write_inode(fs, parent_ino, &parent);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    uint32_t freed = 0U;
    uint32_t orphan_ino = 0U;
    uint32_t orphan_gen = 0U;
    int child_survives = 0;
    if (child_kind == NEVFS_KIND_DIRECTORY || child.links_count <= 1U) {
        if (defer_destroy && child_kind != NEVFS_KIND_DIRECTORY) {
            child.links_count = 0U;
            if (now != 0ULL) child.ctime = now;
            child.change_gen++;
            if (child.change_gen == 0U) child.change_gen = 1U;
            rc = tx_write_inode(fs, child_ino, &child);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            orphan_ino = child_ino;
            orphan_gen = child.generation;
            child_survives = 1;
        } else {
            rc = tx_destroy_inode(fs, child_ino, &child);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            freed = child_ino;
        }
    } else {
        child.links_count--;
        if (now != 0ULL) child.ctime = now;
        child.change_gen++;
        if (child.change_gen == 0U) child.change_gen = 1U;
        rc = tx_write_inode(fs, child_ino, &child);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        child_survives = 1;
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

    dir_hint_min(fs, parent_ino, lbn);
    icache_put(fs, parent_ino, &parent);
    if (child_survives) icache_put(fs, child_ino, &child);
    dcache_put(fs, parent_ino, parent.generation, name, name_len, 0U);
    if (freed_ino_out) *freed_ino_out = freed;
    if (orphan_ino_out) *orphan_ino_out = orphan_ino;
    if (orphan_gen_out) *orphan_gen_out = orphan_gen;
    return NEVFS_OK;
}

int nevfs_dir_remove_ex(NevfsFs* fs, uint32_t parent_ino,
                        uint32_t expected_parent_gen, const uint8_t* name,
                        uint16_t name_len, uint16_t expected_kind,
                        int defer_destroy, uint32_t* orphan_ino_out,
                        uint32_t* orphan_gen_out, uint32_t* freed_ino_out) {
    return nevfs_dir_remove_impl(fs, parent_ino, expected_parent_gen, name,
                                 name_len, expected_kind, defer_destroy,
                                 NULL, NULL, orphan_ino_out, orphan_gen_out,
                                 freed_ino_out);
}

int nevfs_dir_remove_cb(NevfsFs* fs, uint32_t parent_ino,
                        uint32_t expected_parent_gen, const uint8_t* name,
                        uint16_t name_len, uint16_t expected_kind,
                        NevfsCheckOpenCb check_open, void* check_ctx,
                        uint32_t* orphan_ino_out, uint32_t* orphan_gen_out,
                        uint32_t* freed_ino_out) {
    return nevfs_dir_remove_impl(fs, parent_ino, expected_parent_gen, name,
                                 name_len, expected_kind, 0,
                                 check_open, check_ctx, orphan_ino_out,
                                 orphan_gen_out, freed_ino_out);
}

int nevfs_dir_remove(NevfsFs* fs, uint32_t parent_ino,
                     uint32_t expected_parent_gen, const uint8_t* name,
                     uint16_t name_len, uint16_t expected_kind,
                     uint32_t* freed_ino_out) {
    return nevfs_dir_remove_ex(fs, parent_ino, expected_parent_gen, name,
                               name_len, expected_kind, 0, NULL, NULL,
                               freed_ino_out);
}

int nevfs_reap_orphan(NevfsFs* fs, uint32_t ino, uint32_t expected_gen) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, 0, &inode);
    if (rc != NEVFS_OK) return rc;
    if (inode.links_count != 0U || (inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR) {
        return NEVFS_OK;
    }
    tx_begin(fs);
    rc = tx_destroy_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    return tx_commit(fs);
}

void nevfs_set_deferred_flush(NevfsFs* fs, int enable) {
    if (!fs) return;
    fs->deferred_flush = enable ? 1U : 0U;
}

int nevfs_dir_rename(NevfsFs* fs, uint32_t src_dir_ino, uint32_t src_dir_gen,
                     const uint8_t* src_name, uint16_t src_len,
                     uint32_t dst_dir_ino, uint32_t dst_dir_gen,
                     const uint8_t* dst_name, uint16_t dst_len,
                     uint32_t* replaced_freed_ino_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(src_name, src_len) || !valid_name(dst_name, dst_len)) {
        return NEVFS_ERR_INVAL;
    }
    if (replaced_freed_ino_out) *replaced_freed_ino_out = 0U;

    NevfsInode src_dir, dst_dir;
    int rc = nevfs_validate_inode(fs, src_dir_ino, src_dir_gen,
                                  NEVFS_KIND_DIRECTORY, &src_dir);
    if (rc != NEVFS_OK) return rc;
    rc = nevfs_validate_inode(fs, dst_dir_ino, dst_dir_gen,
                              NEVFS_KIND_DIRECTORY, &dst_dir);
    if (rc != NEVFS_OK) return rc;

    uint32_t src_blk = 0U, src_lbn = 0U, src_off = 0U, src_prev = 0U, src_ino = 0U;
    uint8_t src_ftype = 0U;
    rc = dir_find_entry(fs, &src_dir, src_name, src_len, &src_blk, &src_lbn,
                        &src_off, &src_prev, &src_ino, &src_ftype);
    if (rc != NEVFS_OK) return rc;

    NevfsInode src_inode;
    rc = nevfs_validate_inode(fs, src_ino, 0U, 0, &src_inode);
    if (rc != NEVFS_OK) return rc;
    uint16_t src_kind = (src_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR
        ? NEVFS_KIND_DIRECTORY : NEVFS_KIND_FILE;

    uint32_t dst_blk = 0U, dst_off = 0U, dst_prev = 0U, dst_ino = 0U;
    int dst_exists = (dir_find_entry(fs, &dst_dir, dst_name, dst_len,
                                     &dst_blk, NULL, &dst_off, &dst_prev,
                                     &dst_ino, NULL) == NEVFS_OK);
    NevfsInode dst_inode;
    uint16_t dst_kind = 0U;
    if (dst_exists) {
        if (dst_ino == src_ino) {
            return NEVFS_OK;
        }
        rc = nevfs_validate_inode(fs, dst_ino, 0U, 0, &dst_inode);
        if (rc != NEVFS_OK) return rc;
        dst_kind = (dst_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR
            ? NEVFS_KIND_DIRECTORY : NEVFS_KIND_FILE;
        if (src_kind != dst_kind) return NEVFS_ERR_BAD_STATE;
        if (dst_kind == NEVFS_KIND_DIRECTORY) {
            if (dst_ino == NEVFS_ROOT_INO) return NEVFS_ERR_BUSY;
            int empty = 0;
            rc = dir_is_empty(fs, &dst_inode, &empty);
            if (rc != NEVFS_OK) return rc;
            if (!empty) return NEVFS_ERR_BUSY;
        }
    }

    if (src_kind == NEVFS_KIND_DIRECTORY) {
        if (src_dir_ino != dst_dir_ino && !dst_exists
            && dst_dir.links_count >= NEVFS_LINK_MAX) {
            return NEVFS_ERR_NOSPC;
        }
        uint32_t walk = dst_dir_ino;
        uint8_t dotdot[2] = { '.', '.' };
        int reached_root = 0;
        for (uint32_t depth = 0U; depth < 256U; depth++) {
            if (walk == src_ino) return NEVFS_ERR_INVAL;
            if (walk == NEVFS_ROOT_INO) {
                reached_root = 1;
                break;
            }
            NevfsInode w_inode;
            rc = nevfs_validate_inode(fs, walk, 0U, NEVFS_KIND_DIRECTORY,
                                      &w_inode);
            if (rc != NEVFS_OK) return rc;
            uint32_t parent_ino = 0U;
            rc = dir_find_entry(fs, &w_inode, dotdot, 2U, NULL, NULL, NULL,
                                NULL, &parent_ino, NULL);
            if (rc != NEVFS_OK) return rc;
            walk = parent_ino;
        }
        if (!reached_root) return NEVFS_ERR_INVAL;
    }

    tx_begin(fs);
    uint32_t freed_dst = 0U;
    int dst_survives = 0;
    if (dst_exists) {
        uint8_t* dbl = tx_edit(fs, dst_blk, &rc);
        if (!dbl) {
            tx_abort(fs);
            return rc;
        }
        put_le32(dbl + dst_off, src_ino);
        uint16_t sfmt = src_inode.mode & NEVFS_S_IFMT;
        dbl[dst_off + 7] = sfmt == NEVFS_S_IFDIR ? 2U
            : sfmt == NEVFS_S_IFLNK ? 7U : 1U;

        if (dst_kind == NEVFS_KIND_DIRECTORY && dst_dir.links_count > 0U) {
            dst_dir.links_count--;
        }
        if (dst_kind == NEVFS_KIND_DIRECTORY || dst_inode.links_count <= 1U) {
            rc = tx_destroy_inode(fs, dst_ino, &dst_inode);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            freed_dst = dst_ino;
        } else {
            dst_inode.links_count--;
            dst_inode.change_gen++;
            if (dst_inode.change_gen == 0U) dst_inode.change_gen = 1U;
            rc = tx_write_inode(fs, dst_ino, &dst_inode);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            dst_survives = 1;
        }
        rc = tx_dir_remove_at(fs, src_blk, src_off, src_prev);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
    } else {
        rc = tx_dir_remove_at(fs, src_blk, src_off, src_prev);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        NevfsInode* target_dir = (src_dir_ino == dst_dir_ino)
            ? &src_dir : &dst_dir;
        uint16_t sfmt = src_inode.mode & NEVFS_S_IFMT;
        uint8_t add_ftype = sfmt == NEVFS_S_IFDIR ? 2U
            : sfmt == NEVFS_S_IFLNK ? 7U : 1U;
        rc = tx_dir_add_entry(fs, dst_dir_ino, target_dir, src_ino, dst_name,
                              dst_len, add_ftype);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
    }

    if (src_kind == NEVFS_KIND_DIRECTORY && src_dir_ino != dst_dir_ino) {
        uint8_t dotdot[2] = { '.', '.' };
        uint32_t dd_blk = 0U, dd_off = 0U;
        rc = dir_find_entry(fs, &src_inode, dotdot, 2U, &dd_blk, NULL, &dd_off,
                            NULL, NULL, NULL);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        uint8_t* pblk = tx_edit(fs, dd_blk, &rc);
        if (!pblk) {
            tx_abort(fs);
            return rc;
        }
        put_le32(pblk + dd_off, dst_dir_ino);
        if (src_dir.links_count > 0U) src_dir.links_count--;
        dst_dir.links_count++;
    }

    uint64_t now = nevfs_now_sec(fs);
    if (src_dir_ino == dst_dir_ino) {
        if (dst_exists && dst_kind == NEVFS_KIND_DIRECTORY
            && src_dir.links_count > 0U) {
            src_dir.links_count--;
        }
        if (now != 0ULL) {
            src_dir.mtime = now;
            src_dir.ctime = now;
        }
        src_dir.change_gen++;
        if (src_dir.change_gen == 0U) src_dir.change_gen = 1U;
        rc = tx_write_inode(fs, src_dir_ino, &src_dir);
    } else {
        if (now != 0ULL) {
            src_dir.mtime = now;
            src_dir.ctime = now;
            dst_dir.mtime = now;
            dst_dir.ctime = now;
        }
        src_dir.change_gen++;
        if (src_dir.change_gen == 0U) src_dir.change_gen = 1U;
        dst_dir.change_gen++;
        if (dst_dir.change_gen == 0U) dst_dir.change_gen = 1U;
        rc = tx_write_inode(fs, src_dir_ino, &src_dir);
        if (rc == NEVFS_OK) rc = tx_write_inode(fs, dst_dir_ino, &dst_dir);
    }
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

    dir_hint_min(fs, src_dir_ino, src_lbn);
    icache_put(fs, src_dir_ino, &src_dir);
    if (src_dir_ino != dst_dir_ino) icache_put(fs, dst_dir_ino, &dst_dir);
    if (dst_survives) icache_put(fs, dst_ino, &dst_inode);
    dcache_put(fs, src_dir_ino, src_dir.generation, src_name, src_len, 0U);
    dcache_put(fs, dst_dir_ino,
               (src_dir_ino == dst_dir_ino) ? src_dir.generation
                                            : dst_dir.generation,
               dst_name, dst_len, src_ino);
    if (replaced_freed_ino_out) *replaced_freed_ino_out = freed_dst;
    return NEVFS_OK;
}

int nevfs_dir_link(NevfsFs* fs, uint32_t src_dir_ino, uint32_t src_dir_gen,
                   const uint8_t* src_name, uint16_t src_len,
                   uint32_t dst_dir_ino, uint32_t dst_dir_gen,
                   const uint8_t* dst_name, uint16_t dst_len) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(src_name, src_len) || !valid_name(dst_name, dst_len)) {
        return NEVFS_ERR_INVAL;
    }

    NevfsInode src_dir, dst_dir;
    int rc = nevfs_validate_inode(fs, src_dir_ino, src_dir_gen,
                                  NEVFS_KIND_DIRECTORY, &src_dir);
    if (rc != NEVFS_OK) return rc;
    rc = nevfs_validate_inode(fs, dst_dir_ino, dst_dir_gen,
                              NEVFS_KIND_DIRECTORY, &dst_dir);
    if (rc != NEVFS_OK) return rc;

    uint32_t target_ino = 0U;
    rc = nevfs_dir_lookup_inode(fs, src_dir_ino, &src_dir, src_name, src_len,
                                &target_ino, NULL);
    if (rc != NEVFS_OK) return rc;

    NevfsInode target;
    rc = nevfs_validate_inode(fs, target_ino, 0U, NEVFS_KIND_FILE, &target);
    if (rc != NEVFS_OK) return rc == NEVFS_ERR_STALE ? NEVFS_ERR_ISDIR : rc;

    NevfsDirHole hole;
    rc = dir_scan_for_create(fs, &dst_dir, dst_name, dst_len,
                             dir_rec_len((uint8_t)dst_len), &hole);
    if (rc != NEVFS_OK) return rc;
    if (target.links_count >= NEVFS_LINK_MAX) {
        return NEVFS_ERR_NOSPC;
    }

    tx_begin(fs);
    uint8_t link_ftype = (target.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK
        ? 7U : 1U;
    rc = tx_dir_insert_hole(fs, dst_dir_ino, &dst_dir, &hole, target_ino,
                            dst_name, dst_len, link_ftype);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    uint64_t now = nevfs_now_sec(fs);
    target.links_count++;
    if (now != 0ULL) target.ctime = now;
    target.change_gen++;
    if (target.change_gen == 0U) target.change_gen = 1U;
    rc = tx_write_inode(fs, target_ino, &target);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (now != 0ULL) {
        dst_dir.mtime = now;
        dst_dir.ctime = now;
    }
    dst_dir.change_gen++;
    if (dst_dir.change_gen == 0U) dst_dir.change_gen = 1U;
    rc = tx_write_inode(fs, dst_dir_ino, &dst_dir);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    rc = tx_commit(fs);
    if (rc == NEVFS_OK) {
        icache_put(fs, target_ino, &target);
        icache_put(fs, dst_dir_ino, &dst_dir);
        dcache_put(fs, dst_dir_ino, dst_dir.generation,
                   dst_name, dst_len, target_ino);
    }
    return rc;
}

int nevfs_sync(NevfsFs* fs) {
    if (!fs || !fs->mounted) return NEVFS_ERR_INVAL;
    if (fs->gc_count > 0U || fs->io.flush_dirty != NULL) {
        int rc = nevfs_flush_pending(fs, 1);
        if (rc != NEVFS_OK) return rc;
        return NEVFS_OK;
    }
    if (fs->io.flush(fs->io.ctx) != 0) return NEVFS_ERR_IO;
    __atomic_store_n(&fs->unflushed_tx, 0U, __ATOMIC_RELEASE);
    return NEVFS_OK;
}
