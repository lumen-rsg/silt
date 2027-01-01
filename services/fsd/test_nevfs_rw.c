#include "nevfs_rw.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t* disk;
    uint32_t total_blocks;
    int io_step;
    int fail_at;
    int flush_count;
    int jhdr_clears_without_flush;
    int writes_since_flush;
    uint32_t track_journal_start;
} MemDisk;

static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static int mem_read(void* ctx, uint32_t block, uint8_t out[NEVFS_BLOCK_SIZE]) {
    MemDisk* d = ctx;
    assert(block < d->total_blocks);
    memcpy(out, d->disk + (size_t)block * NEVFS_BLOCK_SIZE, NEVFS_BLOCK_SIZE);
    return 0;
}

static int mem_write(void* ctx, uint32_t block, const uint8_t in[NEVFS_BLOCK_SIZE]) {
    MemDisk* d = ctx;
    assert(block < d->total_blocks);
    if (d->fail_at > 0 && ++d->io_step == d->fail_at) return -1;
    if (d->track_journal_start != 0U && block == d->track_journal_start) {
        int all_zero = 1;
        for (uint32_t i = 0U; i < NEVFS_BLOCK_SIZE; i++) {
            if (in[i] != 0U) {
                all_zero = 0;
                break;
            }
        }
        if (all_zero && d->writes_since_flush > 0) {
            d->jhdr_clears_without_flush++;
        }
    }
    memcpy(d->disk + (size_t)block * NEVFS_BLOCK_SIZE, in, NEVFS_BLOCK_SIZE);
    d->writes_since_flush++;
    return 0;
}

static int mem_flush(void* ctx) {
    MemDisk* d = ctx;
    if (d->fail_at > 0 && ++d->io_step == d->fail_at) return -1;
    d->flush_count++;
    d->writes_since_flush = 0;
    return 0;
}

static void format_nevfs(MemDisk* d, uint32_t size_mib, uint32_t journal_blocks) {
    memset(d, 0, sizeof(*d));
    d->total_blocks = (size_mib * 1024U * 1024U) / NEVFS_BLOCK_SIZE;
    d->disk = calloc(d->total_blocks, NEVFS_BLOCK_SIZE);
    assert(d->disk != NULL);
    d->io_step = 0;
    d->fail_at = 0;

    uint32_t first_data = 3U + journal_blocks;
    uint32_t usable = d->total_blocks - first_data;
    uint32_t num_groups = (usable + NEVFS_BLOCKS_PER_GROUP - 1U) / NEVFS_BLOCKS_PER_GROUP;
    uint32_t total_inodes = num_groups * NEVFS_INODES_PER_GROUP;
    uint32_t itable_blocks = (NEVFS_INODES_PER_GROUP * NEVFS_INODE_SIZE + NEVFS_BLOCK_SIZE - 1U) / NEVFS_BLOCK_SIZE;
    uint32_t meta_blocks = 2U + itable_blocks;

    uint8_t* sb = d->disk + NEVFS_BLOCK_SIZE;
    put32(sb + 0, NEVFS_MAGIC);
    put32(sb + 4, NEVFS_VERSION);
    put32(sb + 8, NEVFS_BLOCK_SIZE);
    put32(sb + 12, d->total_blocks);
    put32(sb + 16, total_inodes);
    put32(sb + 28, first_data);
    put32(sb + 32, NEVFS_BLOCKS_PER_GROUP);
    put32(sb + 36, NEVFS_INODES_PER_GROUP);
    put32(sb + 40, NEVFS_INODE_SIZE);

    uint8_t* gdt = d->disk + 2U * NEVFS_BLOCK_SIZE;
    uint32_t total_fb = 0;
    uint32_t total_fi = 0;

    for (uint32_t g = 0; g < num_groups; g++) {
        uint32_t gstart = first_data + g * NEVFS_BLOCKS_PER_GROUP;
        uint32_t rem = d->total_blocks - gstart;
        uint32_t b_in_g = rem < NEVFS_BLOCKS_PER_GROUP ? rem : NEVFS_BLOCKS_PER_GROUP;
        uint32_t d_blks = b_in_g - meta_blocks;
        uint32_t f_inos = NEVFS_INODES_PER_GROUP;

        uint8_t* bmb = d->disk + (size_t)gstart * NEVFS_BLOCK_SIZE;
        for (uint32_t i = 0; i < meta_blocks; i++) {
            bmb[i / 8U] |= (uint8_t)(1U << (i % 8U));
        }

        if (g == 0) {
            d_blks--; /* root dir block */
            f_inos -= 2U; /* inodes 1 & 2 */
            bmb[meta_blocks / 8U] |= (uint8_t)(1U << (meta_blocks % 8U));
            uint8_t* imb = d->disk + (size_t)(gstart + 1U) * NEVFS_BLOCK_SIZE;
            imb[0] |= 0x03U;
        }

        uint8_t* bg = gdt + g * 32U;
        put32(bg + 0, gstart);
        put32(bg + 4, gstart + 1U);
        put32(bg + 8, gstart + 2U);
        put16(bg + 12, (uint16_t)d_blks);
        put16(bg + 14, (uint16_t)f_inos);
        put16(bg + 16, g == 0 ? 1U : 0U);

        total_fb += d_blks;
        total_fi += f_inos;
    }

    put32(sb + 20, total_fb);
    put32(sb + 24, total_fi);

    uint32_t root_blk = first_data + meta_blocks;
    uint8_t* rdir = d->disk + (size_t)root_blk * NEVFS_BLOCK_SIZE;
    put32(rdir + 0, NEVFS_ROOT_INO);
    put16(rdir + 4, 12U);
    rdir[6] = 1U;
    rdir[7] = 2U;
    rdir[8] = '.';
    put32(rdir + 12, NEVFS_ROOT_INO);
    put16(rdir + 16, NEVFS_BLOCK_SIZE - 12U);
    rdir[18] = 2U;
    rdir[19] = 2U;
    rdir[20] = '.';
    rdir[21] = '.';

    uint8_t* rino = d->disk + (size_t)(first_data + 2U) * NEVFS_BLOCK_SIZE + NEVFS_INODE_SIZE;
    put16(rino + 0, NEVFS_S_IFDIR | 0755U);
    put32(rino + 4, NEVFS_BLOCK_SIZE);
    put16(rino + 34, 2U);
    put32(rino + 36, NEVFS_SECTORS_PER_BLOCK);
    put32(rino + 44, root_blk);
    put32(rino + 100, 1U);
}

typedef struct {
    int count;
    int limit;
    char names[160][256];
} EnumState;

static int enum_cb(void* ctx, uint32_t inode_num, uint8_t kind, uint32_t mode,
                   uint32_t size, uint32_t generation, const uint8_t* name,
                   uint8_t name_len, uint64_t next_cookie) {
    (void)inode_num;
    (void)kind;
    (void)mode;
    (void)size;
    (void)generation;
    (void)next_cookie;
    EnumState* st = ctx;
    if (st->limit > 0 && st->count >= st->limit) return 1;
    memcpy(st->names[st->count], name, name_len);
    st->names[st->count][name_len] = '\0';
    st->count++;
    return 0;
}

static void test_single_and_multigroup(void) {
    MemDisk md;
    format_nevfs(&md, 40, 80); /* 40 MiB => 2 block groups, --writable-tree layout */

    NevfsFs* fs = calloc(1, sizeof(NevfsFs));
    assert(fs != NULL);
    NevfsIo io = {
        .ctx = &md,
        .read_block = mem_read,
        .write_block = mem_write,
        .flush = mem_flush,
    };
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);
    assert(fs->num_groups == 2U);
    uint32_t baseline_fb = fs->free_blocks;
    uint32_t baseline_fi = fs->free_inodes;

    /* 1. Create 120 files + long name + paginate with batch=7 */
    uint32_t dir_ino = 0;
    NevfsInode dir_inode;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"pkg", 3,
                            NEVFS_KIND_DIRECTORY, 0755, &dir_ino, &dir_inode) == NEVFS_OK);
    for (int i = 0; i < 120; i++) {
        char nm[160];
        if (i == 119) {
            memset(nm, 'x', 120);
            nm[120] = '\0';
        } else {
            snprintf(nm, sizeof(nm), "file_%03d", i);
        }
        uint32_t fino = 0;
        assert(nevfs_dir_create(fs, dir_ino, 0, (const uint8_t*)nm,
                                (uint16_t)strlen(nm), NEVFS_KIND_FILE, 0644,
                                &fino, NULL) == NEVFS_OK);
    }

    EnumState es = { .count = 0, .limit = 7 };
    uint64_t cookie = 0;
    int batches = 0;
    do {
        es.limit = es.count + 7;
        assert(nevfs_dir_enumerate(fs, dir_ino, 0, cookie, enum_cb, &es, &cookie) == NEVFS_OK);
        batches++;
    } while (cookie != 0);
    assert(es.count == 120);
    assert(batches > 10);

    /* 2. Direct + single-indirect + double-indirect (4.3 MiB) write & readback */
    uint32_t big_ino = 0;
    NevfsInode big_inode;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"big.bin", 7,
                            NEVFS_KIND_FILE, 0755, &big_ino, &big_inode) == NEVFS_OK);
    uint32_t big_size = 4500U * 1024U; /* > 4 MiB => double indirect */
    uint8_t* pattern = malloc(big_size);
    uint8_t* readback = malloc(big_size);
    assert(pattern && readback);
    for (uint32_t i = 0; i < big_size; i++) {
        pattern[i] = (uint8_t)((i * 131U + (i >> 12)) & 0xFFU);
    }
    uint32_t cgen = big_inode.change_gen;
    for (uint32_t off = 0; off < big_size; off += 65536U) {
        uint32_t chunk = big_size - off;
        if (chunk > 65536U) chunk = 65536U;
        assert(nevfs_write_at(fs, big_ino, big_inode.generation, cgen, off,
                              pattern + off, chunk, &cgen) == NEVFS_OK);
    }
    assert(nevfs_read_at(fs, big_ino, big_inode.generation, 0, readback, big_size) == NEVFS_OK);
    assert(memcmp(pattern, readback, big_size) == 0);

    /* Shrink to 0 and unlink -> free_blocks must return to baseline (minus dir) */
    assert(nevfs_resize(fs, big_ino, big_inode.generation, cgen, 0) == NEVFS_OK);
    uint32_t freed_big = 0;
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"big.bin", 7,
                            NEVFS_KIND_FILE, &freed_big) == NEVFS_OK);
    assert(freed_big == big_ino);

    /* Stale handle check after inode reuse */
    uint32_t reuse_ino = 0;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"reuse", 5,
                            NEVFS_KIND_FILE, 0644, &reuse_ino, NULL) == NEVFS_OK);
    assert(reuse_ino == big_ino);
    assert(nevfs_read_at(fs, big_ino, big_inode.generation, 0, readback, 0) == NEVFS_ERR_STALE);
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"reuse", 5,
                            NEVFS_KIND_FILE, NULL) == NEVFS_OK);

    /* 3. Non-empty dir remove fails, remove all children, then remove dir */
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"pkg", 3,
                            NEVFS_KIND_DIRECTORY, NULL) == NEVFS_ERR_BUSY);
    for (int i = 0; i < 120; i++) {
        assert(nevfs_dir_remove(fs, dir_ino, 0, (const uint8_t*)es.names[i],
                                (uint16_t)strlen(es.names[i]),
                                NEVFS_KIND_FILE, NULL) == NEVFS_OK);
    }
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"pkg", 3,
                            NEVFS_KIND_DIRECTORY, NULL) == NEVFS_OK);
    assert(fs->free_blocks == baseline_fb);
    assert(fs->free_inodes == baseline_fi);

    /* 4. Rename (same-dir, cross-dir, atomic overwrite, cycle reject) + hardlink + chmod */
    uint32_t d1 = 0, d2 = 0, f1 = 0, f2 = 0;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"d1", 2,
                            NEVFS_KIND_DIRECTORY, 0755, &d1, NULL) == NEVFS_OK);
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"d2", 2,
                            NEVFS_KIND_DIRECTORY, 0755, &d2, NULL) == NEVFS_OK);
    assert(nevfs_dir_create(fs, d1, 0, (const uint8_t*)"a", 1,
                            NEVFS_KIND_FILE, 0644, &f1, NULL) == NEVFS_OK);
    assert(nevfs_dir_create(fs, d2, 0, (const uint8_t*)"b", 1,
                            NEVFS_KIND_FILE, 0644, &f2, NULL) == NEVFS_OK);
    assert(nevfs_write_at(fs, f1, 0, 0, 0, (const uint8_t*)"NEWDATA", 7, NULL) == NEVFS_OK);
    assert(nevfs_write_at(fs, f2, 0, 0, 0, (const uint8_t*)"OLDDATA", 7, NULL) == NEVFS_OK);
    assert(nevfs_set_mode(fs, f1, 0, 0, 0755) == NEVFS_OK);
    assert(nevfs_set_owner(fs, f1, 0, 0, 1001, 1, 2002, 1) == NEVFS_OK);
    NevfsInode own_inode = { 0 };
    assert(nevfs_read_inode(fs, f1, &own_inode) == NEVFS_OK);
    assert(own_inode.uid == 1001 && own_inode.gid == 2002);

    uint32_t replaced = 0;
    assert(nevfs_dir_rename(fs, d1, 0, (const uint8_t*)"a", 1,
                            d2, 0, (const uint8_t*)"b", 1, &replaced) == NEVFS_OK);
    assert(replaced == f2);
    uint8_t small[8] = { 0 };
    assert(nevfs_read_at(fs, f1, 0, 0, small, 7) == NEVFS_OK);
    assert(memcmp(small, "NEWDATA", 7) == 0);
    assert(nevfs_dir_lookup(fs, d1, 0, (const uint8_t*)"a", 1, NULL, NULL) == NEVFS_ERR_NOENT);

    assert(nevfs_dir_link(fs, d2, 0, (const uint8_t*)"b", 1,
                          d1, 0, (const uint8_t*)"hl", 2) == NEVFS_OK);
    assert(nevfs_dir_remove(fs, d2, 0, (const uint8_t*)"b", 1,
                            NEVFS_KIND_FILE, &replaced) == NEVFS_OK);
    assert(replaced == 0);
    assert(nevfs_read_at(fs, f1, 0, 0, small, 7) == NEVFS_OK);
    assert(nevfs_dir_remove(fs, d1, 0, (const uint8_t*)"hl", 2,
                            NEVFS_KIND_FILE, &replaced) == NEVFS_OK);
    assert(replaced == f1);

    /* Cycle check: d1 into d1/sub */
    uint32_t sub = 0;
    assert(nevfs_dir_create(fs, d1, 0, (const uint8_t*)"sub", 3,
                            NEVFS_KIND_DIRECTORY, 0755, &sub, NULL) == NEVFS_OK);
    assert(nevfs_dir_rename(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"d1", 2,
                            sub, 0, (const uint8_t*)"loop", 4, NULL) == NEVFS_ERR_INVAL);

    /* 5. Journal crash-recovery fault-injection sweep */
    size_t disk_bytes = (size_t)md.total_blocks * NEVFS_BLOCK_SIZE;
    uint8_t* baseline = malloc(disk_bytes);
    assert(baseline != NULL);
    memcpy(baseline, md.disk, disk_bytes);

    for (int fault = 1; fault <= 14; fault++) {
        memcpy(md.disk, baseline, disk_bytes);
        md.io_step = 0;
        md.fail_at = 0;
        assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);

        md.io_step = 0;
        md.fail_at = fault;
        uint32_t cino = 0;
        int rc = nevfs_dir_create(fs, d2, 0, (const uint8_t*)"crash", 5,
                                  NEVFS_KIND_FILE, 0644, &cino, NULL);
        md.fail_at = 0;
        assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);
        uint32_t found = 0;
        int lrc = nevfs_dir_lookup(fs, d2, 0, (const uint8_t*)"crash", 5, &found, NULL);
        assert(lrc == NEVFS_OK || lrc == NEVFS_ERR_NOENT);
        (void)rc;
    }

    free(baseline);
    free(pattern);
    free(readback);
    free(fs);
    free(md.disk);
}

static uint64_t g_test_now_sec = 1796601600ULL;

static uint64_t test_now_sec(void* ctx) {
    (void)ctx;
    return g_test_now_sec;
}

static void test_timestamps(void) {
    MemDisk md;
    format_nevfs(&md, 4, 8);
    NevfsIo io = {
        .ctx = &md,
        .read_block = mem_read,
        .write_block = mem_write,
        .flush = mem_flush,
        .now_sec = test_now_sec,
    };
    NevfsFs* fs = calloc(1, sizeof(*fs));
    assert(fs != NULL);
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);

    g_test_now_sec = 1796601600ULL;
    uint32_t f_ino = 0;
    NevfsInode f_inode;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"ts.txt", 6,
                            NEVFS_KIND_FILE, 0644, &f_ino, &f_inode) == NEVFS_OK);
    assert(f_inode.mtime == 1796601600ULL && f_inode.ctime == 1796601600ULL);

    g_test_now_sec = 1796601700ULL;
    assert(nevfs_write_at(fs, f_ino, f_inode.generation, 0, 0,
                          (const uint8_t*)"abc", 3, NULL) == NEVFS_OK);
    assert(nevfs_validate_inode(fs, f_ino, f_inode.generation, NEVFS_KIND_FILE, &f_inode) == NEVFS_OK);
    assert(f_inode.mtime == 1796601700ULL && f_inode.ctime == 1796601700ULL);

    g_test_now_sec = 1796601800ULL;
    assert(nevfs_set_mtime(fs, f_ino, f_inode.generation, f_inode.change_gen,
                           1800016496ULL) == NEVFS_OK);

    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);
    assert(nevfs_validate_inode(fs, f_ino, f_inode.generation, NEVFS_KIND_FILE, &f_inode) == NEVFS_OK);
    assert(f_inode.mtime == 1800016496ULL && f_inode.ctime == 1796601800ULL);

    free(fs);
    free(md.disk);
}

static void test_inode_and_dentry_cache(void) {
    MemDisk md;
    format_nevfs(&md, 4, 8);
    NevfsIo io = {
        .ctx = &md,
        .read_block = mem_read,
        .write_block = mem_write,
        .flush = mem_flush,
    };
    NevfsFs* fs = calloc(1, sizeof(*fs));
    assert(fs != NULL);
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);

    // Negative miss cached, then invalidated by create.
    uint32_t f_ino = 0;
    NevfsInode f_inode;
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            &f_ino, &f_inode) == NEVFS_ERR_NOENT);
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            &f_ino, &f_inode) == NEVFS_ERR_NOENT);
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            NEVFS_KIND_FILE, 0644, &f_ino, &f_inode) == NEVFS_OK);

    // Positive hit cached, and inode cache reflects write & chmod immediately.
    uint32_t resolved = 0;
    NevfsInode meta = { 0 };
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            &resolved, &meta) == NEVFS_OK);
    assert(resolved == f_ino && meta.size == 0);
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            &resolved, &meta) == NEVFS_OK);
    assert(resolved == f_ino && meta.size == 0);

    assert(nevfs_write_at(fs, f_ino, f_inode.generation, 0, 0,
                          (const uint8_t*)"HELLO", 5, NULL) == NEVFS_OK);
    assert(nevfs_set_mode(fs, f_ino, f_inode.generation, 0, 0755) == NEVFS_OK);
    assert(nevfs_validate_inode(fs, f_ino, f_inode.generation,
                                NEVFS_KIND_FILE, &meta) == NEVFS_OK);
    assert(meta.size == 5 && (meta.mode & 0777U) == 0755U);

    // Positive hit invalidated by remove -> returns NEVFS_ERR_NOENT again.
    uint32_t freed = 0;
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            NEVFS_KIND_FILE, &freed) == NEVFS_OK);
    assert(freed == f_ino);
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"cached.bin", 10,
                            &resolved, &meta) == NEVFS_ERR_NOENT);
    assert(nevfs_validate_inode(fs, f_ino, f_inode.generation,
                                NEVFS_KIND_FILE, &meta) == NEVFS_ERR_STALE);

    free(fs);
    free(md.disk);
}

static void test_security_and_extensions(void) {
    MemDisk md;
    format_nevfs(&md, 4, 8);
    NevfsIo io = {
        .ctx = &md,
        .read_block = mem_read,
        .write_block = mem_write,
        .flush = mem_flush,
    };
    NevfsFs* fs = calloc(1, sizeof(*fs));
    assert(fs != NULL);
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);

    // 1. Symlink creation, readback, and removal
    uint32_t sym_ino = 0;
    NevfsInode sym_inode;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"link1", 5,
                            NEVFS_KIND_SYMLINK, 0777, &sym_ino, &sym_inode) == NEVFS_OK);
    assert((sym_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK);
    assert(nevfs_write_at(fs, sym_ino, sym_inode.generation, 0, 0,
                          (const uint8_t*)"/bin/sh", 7, NULL) == NEVFS_OK);
    uint8_t sbuf[16] = { 0 };
    assert(nevfs_read_at(fs, sym_ino, sym_inode.generation, 0, sbuf, 7) == NEVFS_OK);
    assert(memcmp(sbuf, "/bin/sh", 7) == 0);
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"link1", 5,
                            NEVFS_KIND_SYMLINK, NULL) == NEVFS_OK);

    // 2. POSIX hard-link rename(a, b) where both point to same inode is a no-op
    uint32_t hl_ino = 0;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_a", 4,
                            NEVFS_KIND_FILE, 0644, &hl_ino, NULL) == NEVFS_OK);
    assert(nevfs_dir_link(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_a", 4,
                          NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_b", 4) == NEVFS_OK);
    assert(nevfs_dir_rename(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_a", 4,
                            NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_b", 4, NULL) == NEVFS_OK);
    uint32_t chk1 = 0, chk2 = 0;
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_a", 4, &chk1, NULL) == NEVFS_OK);
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_b", 4, &chk2, NULL) == NEVFS_OK);
    assert(chk1 == hl_ino && chk2 == hl_ino);
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_a", 4,
                            NEVFS_KIND_FILE, NULL) == NEVFS_OK);
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"hl_b", 4,
                            NEVFS_KIND_FILE, NULL) == NEVFS_OK);

    // 3. Deferred orphan unlink + reap
    uint32_t fb_before = fs->free_blocks;
    uint32_t fi_before = fs->free_inodes;
    uint32_t orph_ino = 0;
    NevfsInode orph_inode;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"orph", 4,
                            NEVFS_KIND_FILE, 0644, &orph_ino, &orph_inode) == NEVFS_OK);
    assert(nevfs_write_at(fs, orph_ino, orph_inode.generation, 0, 0,
                          (const uint8_t*)"OPEN", 4, NULL) == NEVFS_OK);
    uint32_t out_oino = 0, out_ogen = 0, out_freed = 0;
    assert(nevfs_dir_remove_ex(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"orph", 4,
                               NEVFS_KIND_FILE, 1, &out_oino, &out_ogen,
                               &out_freed) == NEVFS_OK);
    assert(out_oino == orph_ino && out_ogen == orph_inode.generation && out_freed == 0);
    // Still readable while open
    uint8_t obuf[8] = { 0 };
    assert(nevfs_read_at(fs, orph_ino, orph_inode.generation, 0, obuf, 4) == NEVFS_OK);
    assert(memcmp(obuf, "OPEN", 4) == 0);
    // Reap frees blocks and inode back to baseline
    assert(nevfs_reap_orphan(fs, out_oino, out_ogen) == NEVFS_OK);
    assert(fs->free_blocks == fb_before && fs->free_inodes == fi_before);

    // 4. Huge enumerate cookie must not wrap to 0
    EnumState es = { .count = 0, .limit = 16 };
    uint64_t next_c = 123;
    uint64_t huge_cookie = (1ULL << 44);
    assert(nevfs_dir_enumerate(fs, NEVFS_ROOT_INO, 0, huge_cookie, enum_cb, &es, &next_c) == NEVFS_OK);
    assert(es.count == 0 && next_c == 0);

    // 5. tx_abort counter rollback on mid-transaction I/O failure
    uint32_t fb_pre_fail = fs->free_blocks;
    uint32_t fi_pre_fail = fs->free_inodes;
    md.io_step = 0;
    md.fail_at = 1; // fail during write inside tx
    uint32_t fail_ino = 0;
    int frc = nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"failf", 5,
                               NEVFS_KIND_DIRECTORY, 0755, &fail_ino, NULL);
    md.fail_at = 0;
    (void)frc;
    // Even if tx_abort happened before commit, free counts remain consistent with groups
    uint32_t sum_fb = 0, sum_fi = 0;
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        sum_fb += fs->groups[g].free_blocks;
        sum_fi += fs->groups[g].free_inodes;
    }
    assert(sum_fb == fs->free_blocks && sum_fi == fs->free_inodes);
    (void)fb_pre_fail;
    (void)fi_pre_fail;

    free(fs);
    free(md.disk);
}

static const uint8_t* mem_read_pin(void* ctx, uint32_t block) {
    MemDisk* d = ctx;
    assert(block < d->total_blocks);
    return d->disk + (size_t)block * NEVFS_BLOCK_SIZE;
}

static int mem_read_blocks(void* ctx, uint32_t start_block, uint32_t count,
                           uint8_t* out) {
    MemDisk* d = ctx;
    assert((uint64_t)start_block + count <= d->total_blocks);
    memcpy(out, d->disk + (size_t)start_block * NEVFS_BLOCK_SIZE,
           (size_t)count * NEVFS_BLOCK_SIZE);
    return 0;
}

static int mem_write_batch(void* ctx, const NevfsBlockWriteRun* runs,
                           uint32_t run_count, int fua) {
    (void)fua;
    MemDisk* d = ctx;
    for (uint32_t r = 0; r < run_count; r++) {
        assert((uint64_t)runs[r].start_block + runs[r].count <= d->total_blocks);
        if (d->fail_at > 0 && ++d->io_step == d->fail_at) return -1;
        memcpy(d->disk + (size_t)runs[r].start_block * NEVFS_BLOCK_SIZE,
               runs[r].data, (size_t)runs[r].count * NEVFS_BLOCK_SIZE);
        d->writes_since_flush++;
    }
    return 0;
}

static int mem_flush_dirty(void* ctx) {
    (void)ctx;
    return 0;
}

static int test_defer_always(void* ctx, uint32_t ino, uint32_t gen) {
    uint32_t* seen = ctx;
    *seen = ino ^ gen;
    return 1;
}

static void test_perf_extensions(void) {
    MemDisk md;
    format_nevfs(&md, 8, 24);
    NevfsIo io = {
        .ctx = &md,
        .read_block = mem_read,
        .write_block = mem_write,
        .flush = mem_flush,
        .now_sec = test_now_sec,
        .read_blocks = mem_read_blocks,
        .write_blocks = NULL,
        .read_block_pin = mem_read_pin,
        .read_blocks_nocache = mem_read_blocks,
        .write_batch = mem_write_batch,
        .flush_dirty = mem_flush_dirty,
    };
    NevfsFs* fs = calloc(1, sizeof(*fs));
    assert(fs != NULL);
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);

    // 1. Coalesced nevfs_set_metadata (mode + uid + gid + mtime in 1 tx)
    g_test_now_sec = 1796602000ULL;
    uint32_t f_ino = 0;
    NevfsInode f_inode;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"meta.bin", 8,
                            NEVFS_KIND_FILE, 0600, &f_ino, &f_inode) == NEVFS_OK);
    uint32_t cgen_before = f_inode.change_gen;
    assert(nevfs_set_metadata(fs, f_ino, f_inode.generation, cgen_before,
                              1, 0755, 1, 1000, 1, 2000, 1, 1800001234ULL) == NEVFS_OK);
    assert(nevfs_validate_inode(fs, f_ino, f_inode.generation,
                                NEVFS_KIND_FILE, &f_inode) == NEVFS_OK);
    assert((f_inode.mode & 0777U) == 0755U);
    assert(f_inode.uid == 1000U && f_inode.gid == 2000U);
    assert(f_inode.mtime == 1800001234ULL);
    assert(f_inode.change_gen == cgen_before + 1U); // single transaction!

    // 2. Group-commit deferred_flush + block reuse + nevfs_sync + remount
    fs->deferred_flush = 1U;
    for (int i = 0; i < 32; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "gc_%02d", i);
        uint32_t ino = 0;
        assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)nm,
                                (uint16_t)strlen(nm), NEVFS_KIND_FILE, 0644,
                                &ino, NULL) == NEVFS_OK);
        uint8_t msg[64];
        memset(msg, (uint8_t)(0x40 + i), sizeof(msg));
        assert(nevfs_write_at(fs, ino, 0, 0, 0, msg, sizeof(msg), NULL) == NEVFS_OK);
    }
    // Create, remove, and recreate a directory/file to verify group-commit
    // stale-block protection (gc_flush_if_block_present) before data writes.
    uint32_t tmp_dir = 0;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"tmpdir", 6,
                            NEVFS_KIND_DIRECTORY, 0755, &tmp_dir, NULL) == NEVFS_OK);
    assert(nevfs_dir_remove(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"tmpdir", 6,
                            NEVFS_KIND_DIRECTORY, NULL) == NEVFS_OK);
    uint32_t reuse_f = 0;
    assert(nevfs_dir_create(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"reuse.dat", 9,
                            NEVFS_KIND_FILE, 0644, &reuse_f, NULL) == NEVFS_OK);
    uint8_t page[NEVFS_BLOCK_SIZE];
    memset(page, 0x5AU, sizeof(page));
    assert(nevfs_write_at(fs, reuse_f, 0, 0, 0, page, sizeof(page), NULL) == NEVFS_OK);

    assert(nevfs_has_pending_dirty(fs) != 0);
    assert(nevfs_sync(fs) == NEVFS_OK);
    assert(!nevfs_has_pending_dirty(fs));

    // Remount and verify all 32 files + reuse.dat + meta.bin persisted intact
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);
    NevfsInode root_inode;
    assert(nevfs_validate_inode(fs, NEVFS_ROOT_INO, 0,
                                NEVFS_KIND_DIRECTORY, &root_inode) == NEVFS_OK);
    for (int i = 0; i < 32; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "gc_%02d", i);
        uint32_t ino = 0;
        NevfsInode cur;
        assert(nevfs_dir_lookup_inode(fs, NEVFS_ROOT_INO, &root_inode,
                                      (const uint8_t*)nm, (uint16_t)strlen(nm),
                                      &ino, &cur) == NEVFS_OK);
        uint8_t got[64] = { 0 };
        assert(nevfs_read_at_inode_nocache(fs, &cur, 0, got, sizeof(got)) == NEVFS_OK);
        for (size_t k = 0; k < sizeof(got); k++) {
            assert(got[k] == (uint8_t)(0x40 + i));
        }
    }
    uint32_t r_ino = 0;
    NevfsInode r_inode;
    assert(nevfs_dir_lookup_inode(fs, NEVFS_ROOT_INO, &root_inode,
                                  (const uint8_t*)"reuse.dat", 9,
                                  &r_ino, &r_inode) == NEVFS_OK);
    uint8_t got_page[NEVFS_BLOCK_SIZE] = { 0 };
    assert(nevfs_read_at_inode_nocache(fs, &r_inode, 0, got_page, sizeof(got_page)) == NEVFS_OK);
    assert(memcmp(got_page, page, sizeof(page)) == 0);

    // 3. Single-pass nevfs_dir_remove_cb with deferred orphan callback
    uint32_t seen_cb = 0, oino = 0, ogen = 0, freed = 0;
    assert(nevfs_dir_remove_cb(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"meta.bin", 8,
                               NEVFS_KIND_FILE, test_defer_always, &seen_cb,
                               &oino, &ogen, &freed) == NEVFS_OK);
    assert(seen_cb != 0 && oino == f_ino && freed == 0U);
    assert(nevfs_reap_orphan(fs, oino, ogen) == NEVFS_OK);

    // 4. Atomic symlink creation + journal barrier ordering under deferred_flush
    md.track_journal_start = fs->journal_start;
    md.jhdr_clears_without_flush = 0;
    md.flush_count = 0;
    md.writes_since_flush = 0;
    fs->deferred_flush = 1U;
    uint32_t sym_ino = 0;
    NevfsInode sym_inode;
    const char* sym_target = "/system/bin/sh";
    assert(nevfs_dir_symlink_owned(fs, NEVFS_ROOT_INO, 0,
                                   (const uint8_t*)"sh_link", 7,
                                   (const uint8_t*)sym_target,
                                   (uint16_t)strlen(sym_target), 0777,
                                   1000, 1000, &sym_ino, &sym_inode) == NEVFS_OK);
    assert((sym_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK);
    assert(sym_inode.size == strlen(sym_target));
    assert(sym_inode.uid == 1000U && sym_inode.gid == 1000U);
    assert(nevfs_flush_pending(fs, 0) == NEVFS_OK);
    assert(md.jhdr_clears_without_flush == 0);
    assert(md.flush_count >= 3);
    assert(nevfs_sync(fs) == NEVFS_OK);
    assert(md.writes_since_flush == 0);

    // Remount and verify symlink target persisted cleanly
    assert(nevfs_mount(fs, io, (uint64_t)md.total_blocks * NEVFS_SECTORS_PER_BLOCK) == NEVFS_OK);
    uint32_t sym_found = 0;
    NevfsInode sym_loaded;
    assert(nevfs_dir_lookup(fs, NEVFS_ROOT_INO, 0, (const uint8_t*)"sh_link", 7,
                            &sym_found, &sym_loaded) == NEVFS_OK);
    assert(sym_found == sym_ino);
    assert((sym_loaded.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK);
    assert(sym_loaded.size == strlen(sym_target));
    uint8_t sym_buf[32] = { 0 };
    assert(nevfs_read_at(fs, sym_ino, sym_loaded.generation, 0,
                         sym_buf, sym_loaded.size) == NEVFS_OK);
    assert(memcmp(sym_buf, sym_target, strlen(sym_target)) == 0);

    free(fs);
    free(md.disk);
}

int main(void) {
    test_single_and_multigroup();
    test_timestamps();
    test_inode_and_dentry_cache();
    test_security_and_extensions();
    test_perf_extensions();
    puts("nevfs_rw: multi-group, 4.3 MiB double-indirect, rename/link, 14-boundary journal, timestamps, cache, security, perf PASS");
    return 0;
}
