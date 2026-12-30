#include "nevfs_rw.h"

#include <string.h>

#define NEVFS_SB_BLOCK 1U
#define NEVFS_GDT_BLOCK 2U
#define NEVFS_ICACHE_SLOTS 1024U
#define NEVFS_DCACHE_SLOTS 2048U
#define NEVFS_DCACHE_NAME_MAX 64U

typedef struct {
    const NevfsFs* owner;
    uint64_t mount_seq;
    uint32_t ino;
    NevfsInode inode;
} NevfsInodeCacheEntry;

typedef struct {
    const NevfsFs* owner;
    uint64_t mount_seq;
    uint32_t dir_ino;
    uint32_t dir_change_gen;
    uint32_t name_hash;
    uint32_t child_ino;
    uint16_t name_len;
    uint8_t name[NEVFS_DCACHE_NAME_MAX];
} NevfsDentryCacheEntry;

static uint64_t g_nevfs_next_mount_seq = 1ULL;
static NevfsInodeCacheEntry g_nevfs_icache[NEVFS_ICACHE_SLOTS];
static NevfsDentryCacheEntry g_nevfs_dcache[NEVFS_DCACHE_SLOTS];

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
    NevfsInodeCacheEntry* e = &g_nevfs_icache[ino & (NEVFS_ICACHE_SLOTS - 1U)];
    if (e->owner == fs && e->mount_seq == fs->mount_seq && e->ino == ino) {
        e->mount_seq = 0ULL;
    }
}

static int icache_lookup(const NevfsFs* fs, uint32_t ino, NevfsInode* out) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_count != 0U) return 0;
    const NevfsInodeCacheEntry* e =
        &g_nevfs_icache[ino & (NEVFS_ICACHE_SLOTS - 1U)];
    if (e->owner == fs && e->mount_seq == fs->mount_seq && e->ino == ino) {
        *out = e->inode;
        return 1;
    }
    return 0;
}

static void icache_put(const NevfsFs* fs, uint32_t ino, const NevfsInode* in) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_count != 0U) return;
    NevfsInodeCacheEntry* e = &g_nevfs_icache[ino & (NEVFS_ICACHE_SLOTS - 1U)];
    *e = (NevfsInodeCacheEntry){
        .owner = fs,
        .mount_seq = fs->mount_seq,
        .ino = ino,
        .inode = *in,
    };
}

static uint32_t dcache_hash(uint32_t dir_ino, const uint8_t* name,
                            uint16_t name_len) {
    uint32_t h = 2166136261U ^ dir_ino;
    h *= 16777619U;
    for (uint16_t i = 0; i < name_len; i++) {
        h ^= name[i];
        h *= 16777619U;
    }
    return h;
}

static int dcache_lookup(const NevfsFs* fs, uint32_t dir_ino,
                         uint32_t dir_change_gen, const uint8_t* name,
                         uint16_t name_len, uint32_t* child_ino_out) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_count != 0U
        || name_len == 0U || name_len > NEVFS_DCACHE_NAME_MAX) {
        return 0;
    }
    uint32_t h = dcache_hash(dir_ino, name, name_len);
    const NevfsDentryCacheEntry* e =
        &g_nevfs_dcache[h & (NEVFS_DCACHE_SLOTS - 1U)];
    if (e->owner == fs && e->mount_seq == fs->mount_seq
        && e->dir_ino == dir_ino && e->dir_change_gen == dir_change_gen
        && e->name_hash == h && e->name_len == name_len
        && memcmp(e->name, name, name_len) == 0) {
        *child_ino_out = e->child_ino;
        return 1;
    }
    return 0;
}

static void dcache_put(const NevfsFs* fs, uint32_t dir_ino,
                       uint32_t dir_change_gen, const uint8_t* name,
                       uint16_t name_len, uint32_t child_ino) {
    if (!fs || fs->mount_seq == 0ULL || fs->tx_count != 0U
        || name_len == 0U || name_len > NEVFS_DCACHE_NAME_MAX) {
        return;
    }
    uint32_t h = dcache_hash(dir_ino, name, name_len);
    NevfsDentryCacheEntry* e = &g_nevfs_dcache[h & (NEVFS_DCACHE_SLOTS - 1U)];
    e->owner = fs;
    e->mount_seq = fs->mount_seq;
    e->dir_ino = dir_ino;
    e->dir_change_gen = dir_change_gen;
    e->name_hash = h;
    e->child_ino = child_ino;
    e->name_len = name_len;
    memcpy(e->name, name, name_len);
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

static uint32_t g_nevfs_crc32_table[256];
static uint8_t g_nevfs_crc32_ready;

static void crc32_init_table(void) {
    if (g_nevfs_crc32_ready) return;
    for (uint32_t i = 0; i < 256U; i++) {
        uint32_t c = i;
        for (uint32_t b = 0; b < 8U; b++) {
            c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
        }
        g_nevfs_crc32_table[i] = c;
    }
    g_nevfs_crc32_ready = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    crc32_init_table();
    for (size_t i = 0; i < len; i++) {
        crc = (crc >> 8) ^ g_nevfs_crc32_table[(crc ^ data[i]) & 0xFFU];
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

static void tx_begin(NevfsFs* fs) {
    fs->tx_count = 0;
    fs->tx_data_dirty = 0;
    fs->tx_snap_free_blocks = fs->free_blocks;
    fs->tx_snap_free_inodes = fs->free_inodes;
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        fs->tx_snap_group_fb[g] = fs->groups[g].free_blocks;
        fs->tx_snap_group_fi[g] = fs->groups[g].free_inodes;
        fs->tx_snap_group_dirs[g] = fs->groups[g].used_dirs;
    }
    fs->tx_active = 1;
}

static void tx_abort(NevfsFs* fs) {
    if (fs->tx_active) {
        fs->free_blocks = fs->tx_snap_free_blocks;
        fs->free_inodes = fs->tx_snap_free_inodes;
        for (uint32_t g = 0; g < fs->num_groups; g++) {
            fs->groups[g].free_blocks = fs->tx_snap_group_fb[g];
            fs->groups[g].free_inodes = fs->tx_snap_group_fi[g];
            fs->groups[g].used_dirs = fs->tx_snap_group_dirs[g];
        }
        fs->tx_active = 0;
    }
    fs->tx_count = 0;
    fs->tx_data_dirty = 0;
    nevfs_cache_bump_mount(fs);
}

static int tx_read(NevfsFs* fs, uint32_t block, uint8_t out[NEVFS_BLOCK_SIZE]) {
    if (block >= fs->blocks_count) return NEVFS_ERR_INVAL;
    for (uint32_t i = 0; i < fs->tx_count; i++) {
        if (fs->tx_blocks[i] == block) {
            memcpy(out, fs->tx_data[i], NEVFS_BLOCK_SIZE);
            return NEVFS_OK;
        }
    }
    return fs->io.read_block(fs->io.ctx, block, out) == 0 ? NEVFS_OK : NEVFS_ERR_IO;
}

static uint8_t* tx_edit(NevfsFs* fs, uint32_t block, int* err_out) {
    if (block >= fs->blocks_count) {
        if (err_out) *err_out = NEVFS_ERR_INVAL;
        return NULL;
    }
    for (uint32_t i = 0; i < fs->tx_count; i++) {
        if (fs->tx_blocks[i] == block) {
            if (err_out) *err_out = NEVFS_OK;
            return fs->tx_data[i];
        }
    }
    uint32_t max_blocks = fs->journal_enabled ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    if (fs->tx_count >= max_blocks) {
        if (err_out) *err_out = NEVFS_ERR_NOSPC;
        return NULL;
    }
    if (fs->io.read_block(fs->io.ctx, block, fs->tx_data[fs->tx_count]) != 0) {
        if (err_out) *err_out = NEVFS_ERR_IO;
        return NULL;
    }
    fs->tx_blocks[fs->tx_count] = block;
    if (err_out) *err_out = NEVFS_OK;
    return fs->tx_data[fs->tx_count++];
}

static uint8_t* tx_edit_zero(NevfsFs* fs, uint32_t block, int* err_out) {
    if (block >= fs->blocks_count) {
        if (err_out) *err_out = NEVFS_ERR_INVAL;
        return NULL;
    }
    for (uint32_t i = 0; i < fs->tx_count; i++) {
        if (fs->tx_blocks[i] == block) {
            memset(fs->tx_data[i], 0, NEVFS_BLOCK_SIZE);
            if (err_out) *err_out = NEVFS_OK;
            return fs->tx_data[i];
        }
    }
    uint32_t max_blocks = fs->journal_enabled ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    if (fs->tx_count >= max_blocks) {
        if (err_out) *err_out = NEVFS_ERR_NOSPC;
        return NULL;
    }
    memset(fs->tx_data[fs->tx_count], 0, NEVFS_BLOCK_SIZE);
    fs->tx_blocks[fs->tx_count] = block;
    if (err_out) *err_out = NEVFS_OK;
    return fs->tx_data[fs->tx_count++];
}

static int io_read_blocks(NevfsFs* fs, uint32_t start_block, uint32_t count,
                          uint8_t* out) {
    if (count == 0) return 0;
    if (count > 1U && fs->io.read_blocks) {
        return fs->io.read_blocks(fs->io.ctx, start_block, count, out);
    }
    for (uint32_t i = 0; i < count; i++) {
        if (fs->io.read_block(fs->io.ctx, start_block + i,
                              out + (size_t)i * NEVFS_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int io_write_blocks(NevfsFs* fs, uint32_t start_block, uint32_t count,
                           const uint8_t* in) {
    if (count == 0) return 0;
    if (count > 1U && fs->io.write_blocks) {
        return fs->io.write_blocks(fs->io.ctx, start_block, count, in);
    }
    for (uint32_t i = 0; i < count; i++) {
        if (fs->io.write_block(fs->io.ctx, start_block + i,
                               in + (size_t)i * NEVFS_BLOCK_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

static int tx_commit(NevfsFs* fs) {
    if (fs->failed) return NEVFS_ERR_IO;
    if (fs->tx_count == 0) {
        fs->tx_active = 0;
        return NEVFS_OK;
    }
    int sync_barriers = !fs->deferred_flush
        || (fs->unflushed_tx + 1U >= NEVFS_FLUSH_BATCH_THRESHOLD);

    if (fs->tx_data_dirty) {
        if (sync_barriers && fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }
        fs->tx_data_dirty = 0;
    }

    if (fs->journal_enabled) {
        uint32_t payload_crc = 0xFFFFFFFFU;
        for (uint32_t i = 0; i < fs->tx_count; i++) {
            payload_crc = crc32_update(payload_crc, fs->tx_data[i], NEVFS_BLOCK_SIZE);
        }
        if (io_write_blocks(fs, fs->journal_start + 1U, fs->tx_count,
                            &fs->tx_data[0][0]) != 0) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }
        payload_crc = ~payload_crc;
        if (sync_barriers && fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }

        fs->journal_seq++;
        memset(fs->jhdr_buf, 0, NEVFS_BLOCK_SIZE);
        put_le32(fs->jhdr_buf + 0, NEVFS_JOURNAL_MAGIC);
        put_le32(fs->jhdr_buf + 4, fs->journal_seq);
        put_le32(fs->jhdr_buf + 8, fs->tx_count);
        put_le32(fs->jhdr_buf + 12, payload_crc);
        for (uint32_t i = 0; i < fs->tx_count; i++) {
            put_le32(fs->jhdr_buf + 20U + i * 4U, fs->tx_blocks[i]);
        }
        put_le32(fs->jhdr_buf + 16, 0);
        uint32_t hcrc = crc32_bytes(fs->jhdr_buf, sizeof(NevfsJournalHeader));
        put_le32(fs->jhdr_buf + 16, hcrc);

        if (fs->io.write_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0
            || (sync_barriers && fs->io.flush(fs->io.ctx) != 0)) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }
    }

    for (uint32_t i = 1; i < fs->tx_count; i++) {
        uint32_t key_blk = fs->tx_blocks[i];
        memcpy(fs->scratch, fs->tx_data[i], NEVFS_BLOCK_SIZE);
        uint32_t j = i;
        while (j > 0 && fs->tx_blocks[j - 1U] > key_blk) {
            fs->tx_blocks[j] = fs->tx_blocks[j - 1U];
            memcpy(fs->tx_data[j], fs->tx_data[j - 1U], NEVFS_BLOCK_SIZE);
            j--;
        }
        fs->tx_blocks[j] = key_blk;
        memcpy(fs->tx_data[j], fs->scratch, NEVFS_BLOCK_SIZE);
    }

    uint32_t idx = 0;
    while (idx < fs->tx_count) {
        uint32_t run_start = fs->tx_blocks[idx];
        uint32_t run_len = 1U;
        while (idx + run_len < fs->tx_count
               && fs->tx_blocks[idx + run_len] == run_start + run_len) {
            run_len++;
        }
        if (io_write_blocks(fs, run_start, run_len, &fs->tx_data[idx][0]) != 0) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }
        idx += run_len;
    }
    if (sync_barriers) {
        if (fs->io.flush(fs->io.ctx) != 0) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }
        fs->unflushed_tx = 0;
    } else {
        fs->unflushed_tx++;
    }

    if (fs->journal_enabled) {
        memset(fs->jhdr_buf, 0, NEVFS_BLOCK_SIZE);
        if (fs->io.write_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0) {
            fs->failed = 1;
            return NEVFS_ERR_IO;
        }
    }

    fs->tx_count = 0;
    fs->tx_data_dirty = 0;
    fs->tx_active = 0;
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
    for (uint32_t i = 0; i < 14; i++) {
        out->block[i] = get_le32(raw + 44U + i * 4U);
    }
    out->generation = get_le32(raw + 100);
    if (out->generation == 0) out->generation = 1;
    out->change_gen = get_le32(raw + 104);
    if (out->change_gen == 0) out->change_gen = 1;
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
    for (uint32_t i = 0; i < 14; i++) {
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
    int rc = tx_read(fs, fs->groups[g].inode_bitmap, fs->scratch);
    if (rc != NEVFS_OK) return rc;
    *allocated_out = (fs->scratch[bit / 8U] & (1U << (bit % 8U))) != 0;
    return NEVFS_OK;
}

int nevfs_read_inode(NevfsFs* fs, uint32_t ino, NevfsInode* out) {
    if (!fs || !fs->mounted || !out) return NEVFS_ERR_INVAL;
    uint32_t g, blk, off;
    int rc = inode_location(fs, ino, &g, &blk, &off);
    if (rc != NEVFS_OK) return rc;
    rc = tx_read(fs, blk, fs->scratch);
    if (rc != NEVFS_OK) return rc;
    decode_inode(fs->scratch + off, out);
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

static int tx_sync_sb_gdt(NevfsFs* fs, uint32_t group) {
    int rc;
    uint8_t* sb = tx_edit(fs, NEVFS_SB_BLOCK, &rc);
    if (!sb) return rc;
    put_le32(sb + 20, fs->free_blocks);
    put_le32(sb + 24, fs->free_inodes);

    uint8_t* gdt = tx_edit(fs, NEVFS_GDT_BLOCK, &rc);
    if (!gdt) return rc;
    uint8_t* bg = gdt + group * 32U;
    put_le16(bg + 12, fs->groups[group].free_blocks);
    put_le16(bg + 14, fs->groups[group].free_inodes);
    put_le16(bg + 16, fs->groups[group].used_dirs);
    return NEVFS_OK;
}

static int tx_alloc_block(NevfsFs* fs, uint32_t prefer_group, uint32_t* block_out) {
    if (fs->free_blocks == 0) return NEVFS_ERR_NOSPC;
    uint32_t meta_blocks = 2U + (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE;
    for (uint32_t pass = 0; pass < fs->num_groups; pass++) {
        uint32_t g = (prefer_group + pass) % fs->num_groups;
        if (fs->groups[g].free_blocks == 0) continue;
        int rc = tx_read(fs, fs->groups[g].block_bitmap, fs->scratch);
        if (rc != NEVFS_OK) return rc;
        for (uint32_t bit = meta_blocks; bit < fs->groups[g].blocks_in_group; bit++) {
            if ((fs->scratch[bit / 8U] & (1U << (bit % 8U))) == 0) {
                uint8_t* bm = tx_edit(fs, fs->groups[g].block_bitmap, &rc);
                if (!bm) return rc;
                bm[bit / 8U] |= (uint8_t)(1U << (bit % 8U));
                fs->groups[g].free_blocks--;
                fs->free_blocks--;
                rc = tx_sync_sb_gdt(fs, g);
                if (rc != NEVFS_OK) return rc;
                *block_out = fs->first_data_block + g * NEVFS_BLOCKS_PER_GROUP + bit;
                return NEVFS_OK;
            }
        }
    }
    return NEVFS_ERR_NOSPC;
}

static int tx_free_block(NevfsFs* fs, uint32_t block) {
    if (block < fs->first_data_block || block >= fs->blocks_count) return NEVFS_ERR_INVAL;
    uint32_t rel = block - fs->first_data_block;
    uint32_t g = rel / NEVFS_BLOCKS_PER_GROUP;
    uint32_t bit = rel % NEVFS_BLOCKS_PER_GROUP;
    uint32_t meta_blocks = 2U + (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE;
    if (g >= fs->num_groups || bit < meta_blocks || bit >= fs->groups[g].blocks_in_group) {
        return NEVFS_ERR_INVAL;
    }
    int rc;
    uint8_t* bm = tx_edit(fs, fs->groups[g].block_bitmap, &rc);
    if (!bm) return rc;
    uint8_t mask = (uint8_t)(1U << (bit % 8U));
    if ((bm[bit / 8U] & mask) == 0) return NEVFS_OK;
    bm[bit / 8U] &= (uint8_t)~mask;
    fs->groups[g].free_blocks++;
    fs->free_blocks++;
    return tx_sync_sb_gdt(fs, g);
}

static int tx_alloc_inode(NevfsFs* fs, uint32_t prefer_group, uint32_t* ino_out) {
    if (fs->free_inodes == 0) return NEVFS_ERR_NOSPC;
    for (uint32_t pass = 0; pass < fs->num_groups; pass++) {
        uint32_t g = (prefer_group + pass) % fs->num_groups;
        if (fs->groups[g].free_inodes == 0) continue;
        int rc = tx_read(fs, fs->groups[g].inode_bitmap, fs->scratch);
        if (rc != NEVFS_OK) return rc;
        uint32_t start_bit = (g == 0) ? 2U : 0U;
        for (uint32_t bit = start_bit; bit < NEVFS_INODES_PER_GROUP; bit++) {
            if ((fs->scratch[bit / 8U] & (1U << (bit % 8U))) == 0) {
                uint8_t* bm = tx_edit(fs, fs->groups[g].inode_bitmap, &rc);
                if (!bm) return rc;
                bm[bit / 8U] |= (uint8_t)(1U << (bit % 8U));
                fs->groups[g].free_inodes--;
                fs->free_inodes--;
                rc = tx_sync_sb_gdt(fs, g);
                if (rc != NEVFS_OK) return rc;
                *ino_out = g * NEVFS_INODES_PER_GROUP + bit + 1U;
                return NEVFS_OK;
            }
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
    uint8_t mask = (uint8_t)(1U << (bit % 8U));
    if ((bm[bit / 8U] & mask) != 0) {
        bm[bit / 8U] &= (uint8_t)~mask;
        fs->groups[g].free_inodes++;
        fs->free_inodes++;
        rc = tx_sync_sb_gdt(fs, g);
        if (rc != NEVFS_OK) return rc;
    }
    icache_invalidate_ino(fs, ino);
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
        if (inode->block[12] == 0) {
            *phys_out = 0;
            return NEVFS_OK;
        }
        int rc = tx_read(fs, inode->block[12], fs->indirect_buf);
        if (rc != NEVFS_OK) return rc;
        *phys_out = get_le32(fs->indirect_buf + idx * 4U);
        return NEVFS_OK;
    }
    idx -= NEVFS_INDIRECT_ENTRIES;
    uint32_t d1 = idx / NEVFS_INDIRECT_ENTRIES;
    uint32_t d2 = idx % NEVFS_INDIRECT_ENTRIES;
    if (d1 >= NEVFS_INDIRECT_ENTRIES) return NEVFS_ERR_INVAL;
    if (inode->block[13] == 0) {
        *phys_out = 0;
        return NEVFS_OK;
    }
    int rc = tx_read(fs, inode->block[13], fs->dbl_buf);
    if (rc != NEVFS_OK) return rc;
    uint32_t single = get_le32(fs->dbl_buf + d1 * 4U);
    if (single == 0) {
        *phys_out = 0;
        return NEVFS_OK;
    }
    rc = tx_read(fs, single, fs->indirect_buf);
    if (rc != NEVFS_OK) return rc;
    *phys_out = get_le32(fs->indirect_buf + d2 * 4U);
    return NEVFS_OK;
}

static int ensure_file_block(NevfsFs* fs, uint32_t ino, NevfsInode* inode,
                             uint32_t lbn, uint32_t* phys_out, int zero_new) {
    uint32_t prefer_group = (ino - 1U) / NEVFS_INODES_PER_GROUP;
    int rc;
    if (lbn < NEVFS_DIRECT_BLOCKS) {
        if (inode->block[lbn] != 0) {
            *phys_out = inode->block[lbn];
            return NEVFS_OK;
        }
        uint32_t blk = 0;
        rc = tx_alloc_block(fs, prefer_group, &blk);
        if (rc != NEVFS_OK) return rc;
        if (zero_new) {
            memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
            if (fs->io.write_block(fs->io.ctx, blk, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1;
        }
        inode->block[lbn] = blk;
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
        *phys_out = blk;
        return NEVFS_OK;
    }

    uint32_t idx = lbn - NEVFS_DIRECT_BLOCKS;
    if (idx < NEVFS_INDIRECT_ENTRIES) {
        if (inode->block[12] == 0) {
            uint32_t iblk = 0;
            rc = tx_alloc_block(fs, prefer_group, &iblk);
            if (rc != NEVFS_OK) return rc;
            if (!tx_edit_zero(fs, iblk, &rc)) return rc;
            inode->block[12] = iblk;
            inode->blocks += NEVFS_SECTORS_PER_BLOCK;
        }
        rc = tx_read(fs, inode->block[12], fs->indirect_buf);
        if (rc != NEVFS_OK) return rc;
        uint32_t existing = get_le32(fs->indirect_buf + idx * 4U);
        if (existing != 0) {
            *phys_out = existing;
            return NEVFS_OK;
        }
        uint32_t blk = 0;
        rc = tx_alloc_block(fs, prefer_group, &blk);
        if (rc != NEVFS_OK) return rc;
        if (zero_new) {
            memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
            if (fs->io.write_block(fs->io.ctx, blk, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1;
        }
        uint8_t* ind = tx_edit(fs, inode->block[12], &rc);
        if (!ind) return rc;
        put_le32(ind + idx * 4U, blk);
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
        *phys_out = blk;
        return NEVFS_OK;
    }

    idx -= NEVFS_INDIRECT_ENTRIES;
    uint32_t d1 = idx / NEVFS_INDIRECT_ENTRIES;
    uint32_t d2 = idx % NEVFS_INDIRECT_ENTRIES;
    if (d1 >= NEVFS_INDIRECT_ENTRIES) return NEVFS_ERR_INVAL;

    if (inode->block[13] == 0) {
        uint32_t dblk = 0;
        rc = tx_alloc_block(fs, prefer_group, &dblk);
        if (rc != NEVFS_OK) return rc;
        if (!tx_edit_zero(fs, dblk, &rc)) return rc;
        inode->block[13] = dblk;
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
    }
    rc = tx_read(fs, inode->block[13], fs->dbl_buf);
    if (rc != NEVFS_OK) return rc;
    uint32_t sblk = get_le32(fs->dbl_buf + d1 * 4U);
    if (sblk == 0) {
        rc = tx_alloc_block(fs, prefer_group, &sblk);
        if (rc != NEVFS_OK) return rc;
        if (!tx_edit_zero(fs, sblk, &rc)) return rc;
        uint8_t* dbl = tx_edit(fs, inode->block[13], &rc);
        if (!dbl) return rc;
        put_le32(dbl + d1 * 4U, sblk);
        inode->blocks += NEVFS_SECTORS_PER_BLOCK;
    }
    rc = tx_read(fs, sblk, fs->indirect_buf);
    if (rc != NEVFS_OK) return rc;
    uint32_t existing = get_le32(fs->indirect_buf + d2 * 4U);
    if (existing != 0) {
        *phys_out = existing;
        return NEVFS_OK;
    }
    uint32_t blk = 0;
    rc = tx_alloc_block(fs, prefer_group, &blk);
    if (rc != NEVFS_OK) return rc;
    if (zero_new) {
        memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
        if (fs->io.write_block(fs->io.ctx, blk, fs->scratch2) != 0) {
            return NEVFS_ERR_IO;
        }
        fs->tx_data_dirty = 1;
    }
    uint8_t* ind = tx_edit(fs, sblk, &rc);
    if (!ind) return rc;
    put_le32(ind + d2 * 4U, blk);
    inode->blocks += NEVFS_SECTORS_PER_BLOCK;
    *phys_out = blk;
    return NEVFS_OK;
}

static int tx_may_overflow(const NevfsFs* fs) {
    uint32_t max_blocks = fs->journal_enabled ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    return fs->tx_count + 3U >= max_blocks;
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
            if (blk != 0) {
                inode->block[lbn] = 0;
                if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
                    inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
                }
                rc = tx_free_block(fs, blk);
                if (rc != NEVFS_OK) return rc;
            }
        } else if (lbn < NEVFS_DIRECT_BLOCKS + NEVFS_INDIRECT_ENTRIES) {
            uint32_t idx = lbn - NEVFS_DIRECT_BLOCKS;
            if (inode->block[12] != 0) {
                rc = tx_read(fs, inode->block[12], fs->indirect_buf);
                if (rc != NEVFS_OK) return rc;
                uint32_t blk = get_le32(fs->indirect_buf + idx * 4U);
                if (blk != 0) {
                    uint8_t* ind = tx_edit(fs, inode->block[12], &rc);
                    if (!ind) return rc;
                    put_le32(ind + idx * 4U, 0);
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
            if (d1 < NEVFS_INDIRECT_ENTRIES && inode->block[13] != 0) {
                rc = tx_read(fs, inode->block[13], fs->dbl_buf);
                if (rc != NEVFS_OK) return rc;
                uint32_t sblk = get_le32(fs->dbl_buf + d1 * 4U);
                if (sblk != 0) {
                    rc = tx_read(fs, sblk, fs->indirect_buf);
                    if (rc != NEVFS_OK) return rc;
                    uint32_t blk = get_le32(fs->indirect_buf + d2 * 4U);
                    if (blk != 0) {
                        uint8_t* ind = tx_edit(fs, sblk, &rc);
                        if (!ind) return rc;
                        put_le32(ind + d2 * 4U, 0);
                        if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
                            inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
                        }
                        rc = tx_free_block(fs, blk);
                        if (rc != NEVFS_OK) return rc;
                    }
                    if (d2 == 0 || lbn == keep_blocks) {
                        int empty = 1;
                        rc = tx_read(fs, sblk, fs->indirect_buf);
                        if (rc != NEVFS_OK) return rc;
                        for (uint32_t k = 0; k < NEVFS_INDIRECT_ENTRIES; k++) {
                            if (get_le32(fs->indirect_buf + k * 4U) != 0) {
                                empty = 0;
                                break;
                            }
                        }
                        if (empty) {
                            uint8_t* dbl = tx_edit(fs, inode->block[13], &rc);
                            if (!dbl) return rc;
                            put_le32(dbl + d1 * 4U, 0);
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

    if (keep_blocks <= NEVFS_DIRECT_BLOCKS && inode->block[12] != 0) {
        uint32_t iblk = inode->block[12];
        inode->block[12] = 0;
        if (inode->blocks >= NEVFS_SECTORS_PER_BLOCK) {
            inode->blocks -= NEVFS_SECTORS_PER_BLOCK;
        }
        rc = tx_free_block(fs, iblk);
        if (rc != NEVFS_OK) return rc;
    }
    if (keep_blocks <= NEVFS_DIRECT_BLOCKS + NEVFS_INDIRECT_ENTRIES
        && inode->block[13] != 0) {
        uint32_t dblk = inode->block[13];
        inode->block[13] = 0;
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
    for (uint32_t i = 0; i < NEVFS_BLOCK_SIZE; i++) {
        if (fs->jhdr_buf[i] != 0) {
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

    put_le32(fs->jhdr_buf + 16, 0);
    uint32_t calc_hcrc = crc32_bytes(fs->jhdr_buf, sizeof(NevfsJournalHeader));
    put_le32(fs->jhdr_buf + 16, header_crc);

    int valid = (magic == NEVFS_JOURNAL_MAGIC)
        && (header_crc == calc_hcrc)
        && (count > 0 && count <= fs->journal_max_entries);

    uint32_t targets[NEVFS_TX_MAX_BLOCKS];
    if (valid) {
        uint32_t calc_pcrc = 0xFFFFFFFFU;
        for (uint32_t i = 0; i < count; i++) {
            targets[i] = get_le32(fs->jhdr_buf + 20U + i * 4U);
            if (targets[i] >= fs->blocks_count) {
                valid = 0;
                break;
            }
            if (fs->io.read_block(fs->io.ctx, fs->journal_start + 1U + i,
                                  fs->scratch) != 0) {
                return NEVFS_ERR_IO;
            }
            calc_pcrc = crc32_update(calc_pcrc, fs->scratch, NEVFS_BLOCK_SIZE);
        }
        calc_pcrc = ~calc_pcrc;
        if (valid && calc_pcrc != payload_crc) valid = 0;
    }

    if (valid) {
        for (uint32_t i = 0; i < count; i++) {
            if (fs->io.read_block(fs->io.ctx, fs->journal_start + 1U + i,
                                  fs->scratch) != 0
                || fs->io.write_block(fs->io.ctx, targets[i], fs->scratch) != 0) {
                return NEVFS_ERR_IO;
            }
        }
        if (fs->io.flush(fs->io.ctx) != 0) return NEVFS_ERR_IO;
        fs->journal_seq = seq;
        fs->journal_replayed = 1;
    }

    memset(fs->jhdr_buf, 0, NEVFS_BLOCK_SIZE);
    if (fs->io.write_block(fs->io.ctx, fs->journal_start, fs->jhdr_buf) != 0
        || fs->io.flush(fs->io.ctx) != 0) {
        return NEVFS_ERR_IO;
    }
    return NEVFS_OK;
}

int nevfs_mount(NevfsFs* fs, NevfsIo io, uint64_t total_sectors) {
    if (!fs || !io.read_block || !io.write_block || !io.flush) return NEVFS_ERR_INVAL;
    memset(fs, 0, sizeof(*fs));
    nevfs_cache_bump_mount(fs);
    fs->io = io;

    uint64_t total_blocks = total_sectors / NEVFS_SECTORS_PER_BLOCK;
    if (total_blocks < 16U) return NEVFS_ERR_INVAL;

    if (io.read_block(io.ctx, NEVFS_SB_BLOCK, fs->scratch) != 0) return NEVFS_ERR_IO;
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

    if (fs->blocks_count == 0 || fs->blocks_count > total_blocks
        || fs->inodes_count < 2U
        || fs->first_data_block < 3U
        || fs->first_data_block >= fs->blocks_count) {
        return NEVFS_ERR_INVAL;
    }

    uint32_t usable = fs->blocks_count - fs->first_data_block;
    fs->num_groups = (usable + NEVFS_BLOCKS_PER_GROUP - 1U) / NEVFS_BLOCKS_PER_GROUP;
    if (fs->num_groups == 0 || fs->num_groups > NEVFS_MAX_GROUPS
        || fs->inodes_count != fs->num_groups * NEVFS_INODES_PER_GROUP) {
        return NEVFS_ERR_INVAL;
    }

    if (fs->first_data_block >= 64U) {
        fs->journal_enabled = 1;
        fs->journal_start = 44U;
        fs->journal_max_entries = NEVFS_TX_MAX_BLOCKS;
    } else if (fs->first_data_block >= 19U) {
        fs->journal_enabled = 1;
        fs->journal_start = 8U;
        fs->journal_max_entries = 10U;
    }
    if (fs->journal_enabled
        && (fs->journal_start < 3U
            || fs->journal_start + 1U + fs->journal_max_entries > fs->first_data_block)) {
        return NEVFS_ERR_INVAL;
    }

    if (replay_journal(fs) != NEVFS_OK) return NEVFS_ERR_IO;

    /* Re-read superblock & GDT after potential journal replay */
    if (io.read_block(io.ctx, NEVFS_SB_BLOCK, fs->scratch) != 0) return NEVFS_ERR_IO;
    fs->free_blocks = get_le32(fs->scratch + 20);
    fs->free_inodes = get_le32(fs->scratch + 24);

    if (io.read_block(io.ctx, NEVFS_GDT_BLOCK, fs->scratch) != 0) return NEVFS_ERR_IO;
    uint32_t sum_fb = 0;
    uint32_t sum_fi = 0;
    uint32_t itable_blocks = (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE;
    uint32_t meta_blocks = 2U + itable_blocks;
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        const uint8_t* bg = fs->scratch + g * 32U;
        fs->groups[g].block_bitmap = get_le32(bg + 0);
        fs->groups[g].inode_bitmap = get_le32(bg + 4);
        fs->groups[g].inode_table = get_le32(bg + 8);
        fs->groups[g].free_blocks = get_le16(bg + 12);
        fs->groups[g].free_inodes = get_le16(bg + 14);
        fs->groups[g].used_dirs = get_le16(bg + 16);

        uint32_t g_start = fs->first_data_block + g * NEVFS_BLOCKS_PER_GROUP;
        uint32_t rem = fs->blocks_count - g_start;
        fs->groups[g].blocks_in_group = rem < NEVFS_BLOCKS_PER_GROUP ? rem : NEVFS_BLOCKS_PER_GROUP;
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

    fs->mounted = 1;
    NevfsInode root;
    if (nevfs_read_inode(fs, NEVFS_ROOT_INO, &root) != NEVFS_OK
        || (root.mode & NEVFS_S_IFMT) != NEVFS_S_IFDIR) {
        fs->mounted = 0;
        return NEVFS_ERR_INVAL;
    }
    return NEVFS_OK;
}

static int check_inode_fields(const NevfsInode* in, uint32_t expected_gen,
                              int expected_kind) {
    if (expected_gen != 0 && in->generation != expected_gen) {
        return NEVFS_ERR_STALE;
    }
    uint16_t fmt = in->mode & NEVFS_S_IFMT;
    if (expected_kind == NEVFS_KIND_FILE && fmt != NEVFS_S_IFREG && fmt != NEVFS_S_IFLNK) {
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

int nevfs_read_at_inode(NevfsFs* fs, const NevfsInode* inode,
                        uint64_t offset, uint8_t* out, uint32_t len) {
    if (!fs || !fs->mounted || !inode) return NEVFS_ERR_INVAL;
    if (offset > inode->size || len > inode->size - offset) return NEVFS_ERR_INVAL;
    if (len == 0) return NEVFS_OK;
    if (!out) return NEVFS_ERR_INVAL;

    uint32_t done = 0;
    uint32_t run_phys = 0;
    uint8_t* run_dst = NULL;
    uint32_t run_count = 0;
    while (done < len) {
        uint64_t pos = offset + done;
        uint32_t lbn = (uint32_t)(pos / NEVFS_BLOCK_SIZE);
        uint32_t blk_off = (uint32_t)(pos % NEVFS_BLOCK_SIZE);
        uint32_t chunk = NEVFS_BLOCK_SIZE - blk_off;
        if (chunk > len - done) chunk = len - done;

        uint32_t phys = 0;
        int rc = get_file_block(fs, inode, lbn, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys != 0 && blk_off == 0 && chunk == NEVFS_BLOCK_SIZE
            && fs->tx_count == 0 && fs->io.read_blocks != NULL) {
            if (run_count > 0 && phys == run_phys + run_count
                && run_dst + (size_t)run_count * NEVFS_BLOCK_SIZE == out + done
                && run_count < 16U) {
                run_count++;
            } else {
                if (run_count > 0
                    && io_read_blocks(fs, run_phys, run_count, run_dst) != 0) {
                    return NEVFS_ERR_IO;
                }
                run_phys = phys;
                run_dst = out + done;
                run_count = 1U;
            }
        } else {
            if (run_count > 0) {
                if (io_read_blocks(fs, run_phys, run_count, run_dst) != 0) {
                    return NEVFS_ERR_IO;
                }
                run_count = 0;
            }
            if (phys == 0) {
                memset(out + done, 0, chunk);
            } else {
                rc = tx_read(fs, phys, fs->scratch);
                if (rc != NEVFS_OK) return rc;
                memcpy(out + done, fs->scratch + blk_off, chunk);
            }
        }
        done += chunk;
    }
    if (run_count > 0
        && io_read_blocks(fs, run_phys, run_count, run_dst) != 0) {
        return NEVFS_ERR_IO;
    }
    return NEVFS_OK;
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
    if (len > 0 && !data) return NEVFS_ERR_INVAL;

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, NEVFS_KIND_FILE, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0 && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }
    if (len == 0) {
        if (new_change_gen_out) *new_change_gen_out = inode.change_gen;
        return NEVFS_OK;
    }

    uint32_t old_size = inode.size;
    uint8_t pre_dirty = 0;

    /* Zero-fill partial tail if writing past current EOF within existing block */
    if (offset > old_size && (old_size % NEVFS_BLOCK_SIZE) != 0) {
        uint32_t tail_lbn = old_size / NEVFS_BLOCK_SIZE;
        uint32_t tail_off = old_size % NEVFS_BLOCK_SIZE;
        uint32_t tail_phys = 0;
        rc = get_file_block(fs, &inode, tail_lbn, &tail_phys);
        if (rc != NEVFS_OK) return rc;
        if (tail_phys != 0) {
            if (fs->io.read_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            memset(fs->scratch2 + tail_off, 0, NEVFS_BLOCK_SIZE - tail_off);
            if (fs->io.write_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                return NEVFS_ERR_IO;
            }
            pre_dirty = 1;
        }
    }

    uint32_t done = 0;
    uint32_t run_phys = 0;
    const uint8_t* run_src = NULL;
    uint32_t run_count = 0;
    tx_begin(fs);
    fs->tx_data_dirty = pre_dirty;
    uint32_t tx_limit = fs->journal_enabled ? fs->journal_max_entries : NEVFS_TX_MAX_BLOCKS;
    while (done < len) {
        if (fs->tx_count + 5U > tx_limit) {
            if (run_count > 0) {
                if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                fs->tx_data_dirty = 1;
                run_count = 0;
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

        uint32_t prev_phys = 0;
        rc = get_file_block(fs, &inode, lbn, &prev_phys);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        uint32_t phys = prev_phys;
        if (phys == 0) {
            rc = ensure_file_block(fs, ino, &inode, lbn, &phys, 0);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            if (chunk < NEVFS_BLOCK_SIZE) {
                memset(fs->scratch2, 0, NEVFS_BLOCK_SIZE);
            }
        } else if (chunk < NEVFS_BLOCK_SIZE) {
            if (fs->io.read_block(fs->io.ctx, phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
        }
        if (blk_off == 0 && chunk == NEVFS_BLOCK_SIZE) {
            if (run_count > 0 && phys == run_phys + run_count
                && run_src + (size_t)run_count * NEVFS_BLOCK_SIZE == data + done
                && run_count < 16U) {
                run_count++;
            } else {
                if (run_count > 0) {
                    if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
                        tx_abort(fs);
                        return NEVFS_ERR_IO;
                    }
                    fs->tx_data_dirty = 1;
                }
                run_phys = phys;
                run_src = data + done;
                run_count = 1U;
            }
        } else {
            if (run_count > 0) {
                if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                fs->tx_data_dirty = 1;
                run_count = 0;
            }
            memcpy(fs->scratch2 + blk_off, data + done, chunk);
            if (fs->io.write_block(fs->io.ctx, phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1;
        }

        uint64_t written_end = pos + chunk;
        if (written_end > inode.size) inode.size = (uint32_t)written_end;

        done += chunk;
    }
    if (run_count > 0) {
        if (io_write_blocks(fs, run_phys, run_count, run_src) != 0) {
            tx_abort(fs);
            return NEVFS_ERR_IO;
        }
        fs->tx_data_dirty = 1;
    }

    uint64_t now = nevfs_now_sec(fs);
    if (now != 0) {
        inode.mtime = now;
        inode.ctime = now;
    }
    inode.change_gen++;
    if (inode.change_gen == 0) inode.change_gen = 1;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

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
    if (expected_change_gen != 0 && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }
    if (new_size == inode.size) return NEVFS_OK;

    tx_begin(fs);
    if (new_size < inode.size) {
        uint32_t keep_blocks = (uint32_t)((new_size + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE);
        rc = free_inode_blocks_from(fs, ino, &inode, keep_blocks);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        if ((new_size % NEVFS_BLOCK_SIZE) != 0) {
            uint32_t last_lbn = (uint32_t)(new_size / NEVFS_BLOCK_SIZE);
            uint32_t last_off = (uint32_t)(new_size % NEVFS_BLOCK_SIZE);
            uint32_t last_phys = 0;
            rc = get_file_block(fs, &inode, last_lbn, &last_phys);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            if (last_phys != 0) {
                if (fs->io.read_block(fs->io.ctx, last_phys, fs->scratch2) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                memset(fs->scratch2 + last_off, 0, NEVFS_BLOCK_SIZE - last_off);
                if (fs->io.write_block(fs->io.ctx, last_phys, fs->scratch2) != 0) {
                    tx_abort(fs);
                    return NEVFS_ERR_IO;
                }
                fs->tx_data_dirty = 1;
            }
        }
    } else if ((inode.size % NEVFS_BLOCK_SIZE) != 0) {
        uint32_t tail_lbn = inode.size / NEVFS_BLOCK_SIZE;
        uint32_t tail_off = inode.size % NEVFS_BLOCK_SIZE;
        uint32_t tail_phys = 0;
        rc = get_file_block(fs, &inode, tail_lbn, &tail_phys);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        if (tail_phys != 0) {
            if (fs->io.read_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
            memset(fs->scratch2 + tail_off, 0, NEVFS_BLOCK_SIZE - tail_off);
            if (fs->io.write_block(fs->io.ctx, tail_phys, fs->scratch2) != 0) {
                tx_abort(fs);
                return NEVFS_ERR_IO;
            }
            fs->tx_data_dirty = 1;
        }
    }

    uint64_t now = nevfs_now_sec(fs);
    if (now != 0) {
        inode.mtime = now;
        inode.ctime = now;
    }
    inode.size = (uint32_t)new_size;
    inode.change_gen++;
    if (inode.change_gen == 0) inode.change_gen = 1;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    return tx_commit(fs);
}

int nevfs_set_mode(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                   uint32_t expected_change_gen, uint32_t mode) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if ((mode & ~0777U) != 0) return NEVFS_ERR_INVAL;

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, 0, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0 && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }

    tx_begin(fs);
    inode.mode = (uint16_t)((inode.mode & NEVFS_S_IFMT) | (mode & 0777U));
    uint64_t now = nevfs_now_sec(fs);
    if (now != 0) inode.ctime = now;
    inode.change_gen++;
    if (inode.change_gen == 0) inode.change_gen = 1;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    return tx_commit(fs);
}

int nevfs_set_mtime(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                    uint32_t expected_change_gen, uint64_t mtime_sec) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, 0, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0 && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }

    tx_begin(fs);
    inode.mtime = mtime_sec;
    uint64_t now = nevfs_now_sec(fs);
    inode.ctime = (now != 0) ? now : mtime_sec;
    inode.change_gen++;
    if (inode.change_gen == 0) inode.change_gen = 1;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    return tx_commit(fs);
}

int nevfs_set_owner(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                    uint32_t expected_change_gen, uint32_t uid, int set_uid,
                    uint32_t gid, int set_gid) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if ((set_uid && uid > UINT16_MAX) || (set_gid && gid > UINT16_MAX)) {
        return NEVFS_ERR_INVAL;
    }

    NevfsInode inode;
    int rc = nevfs_validate_inode(fs, ino, expected_gen, 0, &inode);
    if (rc != NEVFS_OK) return rc;
    if (expected_change_gen != 0 && inode.change_gen != expected_change_gen) {
        return NEVFS_ERR_STALE;
    }

    tx_begin(fs);
    if (set_uid) inode.uid = (uint16_t)uid;
    if (set_gid) inode.gid = (uint16_t)gid;
    uint64_t now = nevfs_now_sec(fs);
    if (now != 0) inode.ctime = now;
    inode.change_gen++;
    if (inode.change_gen == 0) inode.change_gen = 1;
    rc = tx_write_inode(fs, ino, &inode);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    return tx_commit(fs);
}

static int dir_find_entry(NevfsFs* fs, const NevfsInode* dir_inode,
                          const uint8_t* name, uint16_t name_len,
                          uint32_t* blk_out, uint32_t* off_out,
                          uint32_t* prev_off_out, uint32_t* child_ino_out,
                          uint8_t* file_type_out) {
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    for (uint32_t b = 0; b < dir_blocks; b++) {
        uint32_t phys = 0;
        int rc = get_file_block(fs, dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0) continue;
        rc = tx_read(fs, phys, fs->scratch);
        if (rc != NEVFS_OK) return rc;

        uint32_t prev = UINT32_MAX;
        for (uint32_t off = 0; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(fs->scratch + off);
            uint16_t rec = get_le16(fs->scratch + off + 4);
            uint8_t nlen = fs->scratch[off + 6];
            uint8_t ftype = fs->scratch[off + 7];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (e_ino != 0 && nlen == name_len
                && memcmp(fs->scratch + off + 8U, name, name_len) == 0) {
                if (blk_out) *blk_out = phys;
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

static int dir_is_empty(NevfsFs* fs, const NevfsInode* dir_inode, int* empty_out) {
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    for (uint32_t b = 0; b < dir_blocks; b++) {
        uint32_t phys = 0;
        int rc = get_file_block(fs, dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0) continue;
        rc = tx_read(fs, phys, fs->scratch);
        if (rc != NEVFS_OK) return rc;
        for (uint32_t off = 0; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(fs->scratch + off);
            uint16_t rec = get_le16(fs->scratch + off + 4);
            uint8_t nlen = fs->scratch[off + 6];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (e_ino != 0) {
                const uint8_t* nm = fs->scratch + off + 8U;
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

static int tx_dir_add_entry(NevfsFs* fs, uint32_t dir_ino, NevfsInode* dir_inode,
                            uint32_t child_ino, const uint8_t* name,
                            uint16_t name_len, uint8_t file_type) {
    uint16_t needed = dir_rec_len((uint8_t)name_len);
    uint32_t dir_blocks = dir_inode->size / NEVFS_BLOCK_SIZE;
    int rc;

    for (uint32_t b = 0; b < dir_blocks; b++) {
        uint32_t phys = 0;
        rc = get_file_block(fs, dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0) continue;
        rc = tx_read(fs, phys, fs->scratch);
        if (rc != NEVFS_OK) return rc;

        for (uint32_t off = 0; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(fs->scratch + off);
            uint16_t rec = get_le16(fs->scratch + off + 4);
            uint8_t nlen = fs->scratch[off + 6];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (e_ino == 0 && rec >= needed) {
                uint8_t* blk = tx_edit(fs, phys, &rc);
                if (!blk) return rc;
                put_le32(blk + off, child_ino);
                put_le16(blk + off + 4, rec);
                blk[off + 6] = (uint8_t)name_len;
                blk[off + 7] = file_type;
                memcpy(blk + off + 8U, name, name_len);
                return NEVFS_OK;
            }
            uint16_t actual = dir_rec_len(nlen);
            if (e_ino != 0 && rec >= actual + needed) {
                uint8_t* blk = tx_edit(fs, phys, &rc);
                if (!blk) return rc;
                put_le16(blk + off + 4, actual);
                uint32_t new_off = off + actual;
                uint16_t new_rec = (uint16_t)(rec - actual);
                put_le32(blk + new_off, child_ino);
                put_le16(blk + new_off + 4, new_rec);
                blk[new_off + 6] = (uint8_t)name_len;
                blk[new_off + 7] = file_type;
                memcpy(blk + new_off + 8U, name, name_len);
                return NEVFS_OK;
            }
            off += rec;
        }
    }

    uint32_t new_blk = 0;
    rc = ensure_file_block(fs, dir_ino, dir_inode, dir_blocks, &new_blk, 0);
    if (rc != NEVFS_OK) return rc;
    uint8_t* blk = tx_edit_zero(fs, new_blk, &rc);
    if (!blk) return rc;
    put_le32(blk + 0, child_ino);
    put_le16(blk + 4, NEVFS_BLOCK_SIZE);
    blk[6] = (uint8_t)name_len;
    blk[7] = file_type;
    memcpy(blk + 8U, name, name_len);
    dir_inode->size += NEVFS_BLOCK_SIZE;
    return NEVFS_OK;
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
        put_le32(blk + off, 0);
        blk[off + 6] = 0;
        blk[off + 7] = 0;
    }
    return NEVFS_OK;
}

int nevfs_dir_lookup(NevfsFs* fs, uint32_t dir_ino, uint32_t expected_dir_gen,
                     const uint8_t* name, uint16_t name_len,
                     uint32_t* child_ino_out, NevfsInode* child_inode_out) {
    if (!fs || !fs->mounted || !name || name_len == 0 || name_len > NEVFS_NAME_MAX) {
        return NEVFS_ERR_INVAL;
    }
    NevfsInode dir_inode;
    int rc = nevfs_validate_inode(fs, dir_ino, expected_dir_gen,
                                  NEVFS_KIND_DIRECTORY, &dir_inode);
    if (rc != NEVFS_OK) return rc;
    uint32_t child_ino = 0;
    if (!dcache_lookup(fs, dir_ino, dir_inode.change_gen,
                       name, name_len, &child_ino)) {
        rc = dir_find_entry(fs, &dir_inode, name, name_len, NULL, NULL, NULL,
                            &child_ino, NULL);
        if (rc == NEVFS_OK) {
            dcache_put(fs, dir_ino, dir_inode.change_gen,
                       name, name_len, child_ino);
        } else if (rc == NEVFS_ERR_NOENT) {
            dcache_put(fs, dir_ino, dir_inode.change_gen,
                       name, name_len, 0U);
        }
        if (rc != NEVFS_OK) return rc;
    } else if (child_ino == 0U) {
        return NEVFS_ERR_NOENT;
    }
    if (child_ino_out) *child_ino_out = child_ino;
    if (child_inode_out) {
        rc = nevfs_validate_inode(fs, child_ino, 0, 0, child_inode_out);
        if (rc != NEVFS_OK) return rc;
    }
    return NEVFS_OK;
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

    if (next_cookie_out) *next_cookie_out = 0;
    uint32_t dir_blocks = dir_inode.size / NEVFS_BLOCK_SIZE;
    uint64_t start_blk = start_cookie / NEVFS_BLOCK_SIZE;
    uint32_t start_off = (uint32_t)(start_cookie % NEVFS_BLOCK_SIZE);
    if (start_blk >= dir_blocks) {
        return NEVFS_OK;
    }

    for (uint32_t b = (uint32_t)start_blk; b < dir_blocks; b++) {
        uint32_t phys = 0;
        rc = get_file_block(fs, &dir_inode, b, &phys);
        if (rc != NEVFS_OK) return rc;
        if (phys == 0) {
            start_off = 0;
            continue;
        }
        rc = tx_read(fs, phys, fs->scratch2);
        if (rc != NEVFS_OK) return rc;

        for (uint32_t off = 0; off + 8U <= NEVFS_BLOCK_SIZE;) {
            uint32_t e_ino = get_le32(fs->scratch2 + off);
            uint16_t rec = get_le16(fs->scratch2 + off + 4);
            uint8_t nlen = fs->scratch2[off + 6];
            if (rec < 8U || rec > NEVFS_BLOCK_SIZE - off || nlen > rec - 8U) {
                return NEVFS_ERR_IO;
            }
            if (off >= start_off && e_ino != 0) {
                const uint8_t* nm = fs->scratch2 + off + 8U;
                int dot = (nlen == 1U && nm[0] == '.');
                int dotdot = (nlen == 2U && nm[0] == '.' && nm[1] == '.');
                if (!dot && !dotdot) {
                    NevfsInode child;
                    rc = nevfs_read_inode(fs, e_ino, &child);
                    if (rc != NEVFS_OK) return rc;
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
        start_off = 0;
    }
    if (next_cookie_out) *next_cookie_out = 0;
    return NEVFS_OK;
}

int nevfs_dir_create_owned(NevfsFs* fs, uint32_t parent_ino,
                           uint32_t expected_parent_gen, const uint8_t* name,
                           uint16_t name_len, uint16_t kind, uint32_t mode,
                           uint16_t uid, uint16_t gid,
                           uint32_t* new_ino_out, NevfsInode* new_inode_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(name, name_len) || (mode & ~0777U) != 0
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

    if (dir_find_entry(fs, &parent, name, name_len, NULL, NULL, NULL, NULL, NULL)
        == NEVFS_OK) {
        return NEVFS_ERR_EXIST;
    }

    tx_begin(fs);
    uint32_t prefer_group = (parent_ino - 1U) / NEVFS_INODES_PER_GROUP;
    uint32_t new_ino = 0;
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
    if (next_gen == 0) next_gen = 1U;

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
        uint32_t dir_blk = 0;
        rc = tx_alloc_block(fs, (new_ino - 1U) / NEVFS_INODES_PER_GROUP, &dir_blk);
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
        rc = tx_sync_sb_gdt(fs, cg);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        parent.links_count++;
    }

    rc = tx_write_inode(fs, new_ino, &child);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    uint8_t ftype = kind == NEVFS_KIND_DIRECTORY ? 2U
        : kind == NEVFS_KIND_SYMLINK ? 7U : 1U;
    rc = tx_dir_add_entry(fs, parent_ino, &parent, new_ino, name, name_len, ftype);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (now != 0) {
        parent.mtime = now;
        parent.ctime = now;
    }
    parent.change_gen++;
    if (parent.change_gen == 0) parent.change_gen = 1;
    rc = tx_write_inode(fs, parent_ino, &parent);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;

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

static int tx_destroy_inode(NevfsFs* fs, uint32_t ino, NevfsInode* inode) {
    int is_dir = (inode->mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR;
    int rc = free_inode_blocks_from(fs, ino, inode, 0);
    if (rc != NEVFS_OK) return rc;
    inode->size = 0;
    inode->links_count = 0;
    inode->generation++;
    if (inode->generation == 0) inode->generation = 1;
    inode->change_gen++;
    if (inode->change_gen == 0) inode->change_gen = 1;
    rc = tx_write_inode(fs, ino, inode);
    if (rc != NEVFS_OK) return rc;
    if (is_dir) {
        uint32_t g = (ino - 1U) / NEVFS_INODES_PER_GROUP;
        if (fs->groups[g].used_dirs > 0) fs->groups[g].used_dirs--;
    }
    return tx_free_inode_bitmap(fs, ino);
}

int nevfs_dir_remove_ex(NevfsFs* fs, uint32_t parent_ino,
                        uint32_t expected_parent_gen, const uint8_t* name,
                        uint16_t name_len, uint16_t expected_kind,
                        int defer_destroy, uint32_t* orphan_ino_out,
                        uint32_t* orphan_gen_out, uint32_t* freed_ino_out) {
    if (!fs || !fs->mounted || fs->failed) return NEVFS_ERR_IO;
    if (!valid_name(name, name_len)) return NEVFS_ERR_INVAL;
    if (freed_ino_out) *freed_ino_out = 0;
    if (orphan_ino_out) *orphan_ino_out = 0;
    if (orphan_gen_out) *orphan_gen_out = 0;

    NevfsInode parent;
    int rc = nevfs_validate_inode(fs, parent_ino, expected_parent_gen,
                                  NEVFS_KIND_DIRECTORY, &parent);
    if (rc != NEVFS_OK) return rc;

    uint32_t blk = 0, off = 0, prev_off = 0, child_ino = 0;
    rc = dir_find_entry(fs, &parent, name, name_len, &blk, &off, &prev_off,
                        &child_ino, NULL);
    if (rc != NEVFS_OK) return rc;

    NevfsInode child;
    rc = nevfs_validate_inode(fs, child_ino, 0, 0, &child);
    if (rc != NEVFS_OK) return rc;

    uint16_t child_fmt = child.mode & NEVFS_S_IFMT;
    uint16_t child_kind = child_fmt == NEVFS_S_IFDIR ? NEVFS_KIND_DIRECTORY
        : child_fmt == NEVFS_S_IFLNK ? NEVFS_KIND_SYMLINK : NEVFS_KIND_FILE;
    if (expected_kind != 0 && child_kind != expected_kind
        && !(expected_kind == NEVFS_KIND_FILE && child_kind == NEVFS_KIND_SYMLINK)) {
        return NEVFS_ERR_INVAL;
    }

    if (child_kind == NEVFS_KIND_DIRECTORY) {
        if (child_ino == NEVFS_ROOT_INO) return NEVFS_ERR_BUSY;
        int empty = 0;
        rc = dir_is_empty(fs, &child, &empty);
        if (rc != NEVFS_OK) return rc;
        if (!empty) return NEVFS_ERR_BUSY;
    }

    tx_begin(fs);
    rc = tx_dir_remove_at(fs, blk, off, prev_off);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (child_kind == NEVFS_KIND_DIRECTORY && parent.links_count > 0) {
        parent.links_count--;
    }
    uint64_t now = nevfs_now_sec(fs);
    if (now != 0) {
        parent.mtime = now;
        parent.ctime = now;
    }
    parent.change_gen++;
    if (parent.change_gen == 0) parent.change_gen = 1;
    rc = tx_write_inode(fs, parent_ino, &parent);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    uint32_t freed = 0;
    uint32_t orphan_ino = 0;
    uint32_t orphan_gen = 0;
    if (child_kind == NEVFS_KIND_DIRECTORY || child.links_count <= 1U) {
        if (defer_destroy && child_kind != NEVFS_KIND_DIRECTORY) {
            child.links_count = 0;
            if (now != 0) child.ctime = now;
            child.change_gen++;
            if (child.change_gen == 0) child.change_gen = 1;
            rc = tx_write_inode(fs, child_ino, &child);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
            orphan_ino = child_ino;
            orphan_gen = child.generation;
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
        if (now != 0) child.ctime = now;
        child.change_gen++;
        if (child.change_gen == 0) child.change_gen = 1;
        rc = tx_write_inode(fs, child_ino, &child);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;
    if (freed_ino_out) *freed_ino_out = freed;
    if (orphan_ino_out) *orphan_ino_out = orphan_ino;
    if (orphan_gen_out) *orphan_gen_out = orphan_gen;
    return NEVFS_OK;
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
    if (replaced_freed_ino_out) *replaced_freed_ino_out = 0;

    NevfsInode src_dir, dst_dir;
    int rc = nevfs_validate_inode(fs, src_dir_ino, src_dir_gen,
                                  NEVFS_KIND_DIRECTORY, &src_dir);
    if (rc != NEVFS_OK) return rc;
    rc = nevfs_validate_inode(fs, dst_dir_ino, dst_dir_gen,
                              NEVFS_KIND_DIRECTORY, &dst_dir);
    if (rc != NEVFS_OK) return rc;

    uint32_t src_blk = 0, src_off = 0, src_prev = 0, src_ino = 0;
    uint8_t src_ftype = 0;
    rc = dir_find_entry(fs, &src_dir, src_name, src_len, &src_blk, &src_off,
                        &src_prev, &src_ino, &src_ftype);
    if (rc != NEVFS_OK) return rc;

    NevfsInode src_inode;
    rc = nevfs_validate_inode(fs, src_ino, 0, 0, &src_inode);
    if (rc != NEVFS_OK) return rc;
    uint16_t src_kind = (src_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR
        ? NEVFS_KIND_DIRECTORY : NEVFS_KIND_FILE;

    uint32_t dst_blk = 0, dst_off = 0, dst_prev = 0, dst_ino = 0;
    int dst_exists = (dir_find_entry(fs, &dst_dir, dst_name, dst_len,
                                     &dst_blk, &dst_off, &dst_prev, &dst_ino,
                                     NULL) == NEVFS_OK);
    NevfsInode dst_inode;
    uint16_t dst_kind = 0;
    if (dst_exists) {
        if (dst_ino == src_ino) {
            /* POSIX rename(2): if old and new refer to the same existing file,
             * rename() succeeds without modifying either link. */
            return NEVFS_OK;
        }
        rc = nevfs_validate_inode(fs, dst_ino, 0, 0, &dst_inode);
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

    /* Cycle check: moving a directory cannot place it inside itself/descendant.
     * Fail closed if we do not reach NEVFS_ROOT_INO within the depth bound. */
    if (src_kind == NEVFS_KIND_DIRECTORY) {
        if (src_dir_ino != dst_dir_ino && !dst_exists
            && dst_dir.links_count >= NEVFS_LINK_MAX) {
            return NEVFS_ERR_NOSPC;
        }
        uint32_t walk = dst_dir_ino;
        uint8_t dotdot[2] = { '.', '.' };
        int reached_root = 0;
        for (uint32_t depth = 0; depth < 256U; depth++) {
            if (walk == src_ino) return NEVFS_ERR_INVAL;
            if (walk == NEVFS_ROOT_INO) {
                reached_root = 1;
                break;
            }
            NevfsInode w_inode;
            rc = nevfs_validate_inode(fs, walk, 0, NEVFS_KIND_DIRECTORY, &w_inode);
            if (rc != NEVFS_OK) return rc;
            uint32_t parent_ino = 0;
            rc = dir_find_entry(fs, &w_inode, dotdot, 2U, NULL, NULL, NULL,
                                &parent_ino, NULL);
            if (rc != NEVFS_OK) return rc;
            walk = parent_ino;
        }
        if (!reached_root) return NEVFS_ERR_INVAL;
    }

    tx_begin(fs);
    uint32_t freed_dst = 0;
    if (dst_exists) {
        /* Overwrite dst entry in place with src_ino */
        uint8_t* dbl = tx_edit(fs, dst_blk, &rc);
        if (!dbl) {
            tx_abort(fs);
            return rc;
        }
        put_le32(dbl + dst_off, src_ino);
        uint16_t sfmt = src_inode.mode & NEVFS_S_IFMT;
        dbl[dst_off + 7] = sfmt == NEVFS_S_IFDIR ? 2U
            : sfmt == NEVFS_S_IFLNK ? 7U : 1U;

        if (dst_kind == NEVFS_KIND_DIRECTORY && dst_dir.links_count > 0) {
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
            if (dst_inode.change_gen == 0) dst_inode.change_gen = 1;
            rc = tx_write_inode(fs, dst_ino, &dst_inode);
            if (rc != NEVFS_OK) {
                tx_abort(fs);
                return rc;
            }
        }
        /* Re-find src entry in case same directory block shifted? Overwrite-in-place did not shift rec_lens! */
        rc = tx_dir_remove_at(fs, src_blk, src_off, src_prev);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
    } else {
        /* Remove source first so same-directory rename can reuse freed space if needed */
        rc = tx_dir_remove_at(fs, src_blk, src_off, src_prev);
        if (rc != NEVFS_OK) {
            tx_abort(fs);
            return rc;
        }
        NevfsInode* target_dir = (src_dir_ino == dst_dir_ino) ? &src_dir : &dst_dir;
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
        uint32_t dd_blk = 0, dd_off = 0;
        rc = dir_find_entry(fs, &src_inode, dotdot, 2U, &dd_blk, &dd_off, NULL,
                            NULL, NULL);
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
        if (src_dir.links_count > 0) src_dir.links_count--;
        dst_dir.links_count++;
    }

    uint64_t now = nevfs_now_sec(fs);
    if (src_dir_ino == dst_dir_ino) {
        if (dst_exists && dst_kind == NEVFS_KIND_DIRECTORY && src_dir.links_count > 0) {
            src_dir.links_count--;
        }
        if (now != 0) {
            src_dir.mtime = now;
            src_dir.ctime = now;
        }
        src_dir.change_gen++;
        if (src_dir.change_gen == 0) src_dir.change_gen = 1;
        rc = tx_write_inode(fs, src_dir_ino, &src_dir);
    } else {
        if (now != 0) {
            src_dir.mtime = now;
            src_dir.ctime = now;
            dst_dir.mtime = now;
            dst_dir.ctime = now;
        }
        src_dir.change_gen++;
        if (src_dir.change_gen == 0) src_dir.change_gen = 1;
        dst_dir.change_gen++;
        if (dst_dir.change_gen == 0) dst_dir.change_gen = 1;
        rc = tx_write_inode(fs, src_dir_ino, &src_dir);
        if (rc == NEVFS_OK) rc = tx_write_inode(fs, dst_dir_ino, &dst_dir);
    }
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }

    rc = tx_commit(fs);
    if (rc != NEVFS_OK) return rc;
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

    uint32_t target_ino = 0;
    rc = dir_find_entry(fs, &src_dir, src_name, src_len, NULL, NULL, NULL,
                        &target_ino, NULL);
    if (rc != NEVFS_OK) return rc;

    NevfsInode target;
    rc = nevfs_validate_inode(fs, target_ino, 0, NEVFS_KIND_FILE, &target);
    if (rc != NEVFS_OK) return rc == NEVFS_ERR_STALE ? NEVFS_ERR_ISDIR : rc;

    if (dir_find_entry(fs, &dst_dir, dst_name, dst_len, NULL, NULL, NULL,
                       NULL, NULL) == NEVFS_OK) {
        return NEVFS_ERR_EXIST;
    }
    if (target.links_count >= NEVFS_LINK_MAX) {
        return NEVFS_ERR_NOSPC;
    }

    tx_begin(fs);
    uint8_t link_ftype = (target.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK ? 7U : 1U;
    rc = tx_dir_add_entry(fs, dst_dir_ino, &dst_dir, target_ino, dst_name,
                          dst_len, link_ftype);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    uint64_t now = nevfs_now_sec(fs);
    target.links_count++;
    if (now != 0) target.ctime = now;
    target.change_gen++;
    if (target.change_gen == 0) target.change_gen = 1;
    rc = tx_write_inode(fs, target_ino, &target);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    if (now != 0) {
        dst_dir.mtime = now;
        dst_dir.ctime = now;
    }
    dst_dir.change_gen++;
    if (dst_dir.change_gen == 0) dst_dir.change_gen = 1;
    rc = tx_write_inode(fs, dst_dir_ino, &dst_dir);
    if (rc != NEVFS_OK) {
        tx_abort(fs);
        return rc;
    }
    return tx_commit(fs);
}

int nevfs_sync(NevfsFs* fs) {
    if (!fs || !fs->mounted) return NEVFS_ERR_INVAL;
    if (fs->io.flush(fs->io.ctx) != 0) return NEVFS_ERR_IO;
    fs->unflushed_tx = 0;
    return NEVFS_OK;
}
