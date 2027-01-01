#pragma once

#include <stddef.h>
#include <stdint.h>

#define NEVFS_BLOCK_SIZE 4096U
#define NEVFS_SECTOR_SIZE 512U
#define NEVFS_SECTORS_PER_BLOCK (NEVFS_BLOCK_SIZE / NEVFS_SECTOR_SIZE)
#define NEVFS_MAGIC 0x4E564653U
#define NEVFS_VERSION 1U
#define NEVFS_INODE_SIZE 128U
#define NEVFS_BLOCKS_PER_GROUP 8192U
#define NEVFS_INODES_PER_GROUP 2048U
#define NEVFS_MAX_GROUPS 64U
#define NEVFS_ROOT_INO 2U
#define NEVFS_MAX_FILE_SIZE (512U * 1024U * 1024U)
#define NEVFS_NAME_MAX 255U
#define NEVFS_DIRECT_BLOCKS 12U
#define NEVFS_INDIRECT_ENTRIES (NEVFS_BLOCK_SIZE / 4U)
#define NEVFS_TX_MAX_BLOCKS 16U
#define NEVFS_JOURNAL_MAGIC 0x314A564EU /* "NVJ1" */

#define NEVFS_S_IFMT 0xF000U
#define NEVFS_S_IFREG 0x8000U
#define NEVFS_S_IFDIR 0x4000U
#define NEVFS_S_IFLNK 0xA000U

#define NEVFS_KIND_FILE 1U
#define NEVFS_KIND_DIRECTORY 2U
#define NEVFS_KIND_SYMLINK 3U

#define NEVFS_LINK_MAX 65000U
#define NEVFS_FLUSH_BATCH_THRESHOLD 16U

typedef enum {
    NEVFS_OK = 0,
    NEVFS_ERR_IO = -1,
    NEVFS_ERR_INVAL = -2,
    NEVFS_ERR_NOENT = -3,
    NEVFS_ERR_EXIST = -4,
    NEVFS_ERR_NOSPC = -5,
    NEVFS_ERR_BUSY = -6,
    NEVFS_ERR_STALE = -7,
    NEVFS_ERR_BAD_STATE = -8,
    NEVFS_ERR_ISDIR = -9,
    NEVFS_ERR_NOTDIR = -10,
} NevfsStatus;

typedef struct {
    uint32_t start_block;
    uint32_t count;
    const uint8_t* data;
} NevfsBlockWriteRun;

typedef struct {
    void* ctx;
    int (*read_block)(void* ctx, uint32_t block, uint8_t out[NEVFS_BLOCK_SIZE]);
    int (*write_block)(void* ctx, uint32_t block,
                       const uint8_t in[NEVFS_BLOCK_SIZE]);
    int (*flush)(void* ctx);
    uint64_t (*now_sec)(void* ctx);
    int (*read_blocks)(void* ctx, uint32_t start_block, uint32_t count,
                       uint8_t* out);
    int (*write_blocks)(void* ctx, uint32_t start_block, uint32_t count,
                        const uint8_t* in);
    const uint8_t* (*read_block_pin)(void* ctx, uint32_t block);
    int (*read_blocks_nocache)(void* ctx, uint32_t start_block,
                               uint32_t count, uint8_t* out);
    int (*write_batch)(void* ctx, const NevfsBlockWriteRun* runs,
                       uint32_t run_count, int bypass_wb);
    int (*flush_dirty)(void* ctx);
} NevfsIo;

typedef struct {
    uint32_t block_bitmap;
    uint32_t inode_bitmap;
    uint32_t inode_table;
    uint16_t free_blocks;
    uint16_t free_inodes;
    uint16_t used_dirs;
    uint16_t next_block_bit;
    uint16_t next_inode_bit;
    uint32_t data_start;
    uint32_t blocks_in_group;
} NevfsGroup;

typedef struct {
    uint16_t mode;
    uint16_t uid;
    uint32_t size;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint16_t gid;
    uint16_t links_count;
    uint32_t blocks; /* in 512-byte sectors */
    uint32_t flags;
    uint32_t block[14]; /* 0..11 direct, 12 single, 13 double */
    uint32_t generation;
    uint32_t change_gen;
} NevfsInode;

typedef int (*NevfsEnumCb)(void* ctx, uint32_t inode_num, uint8_t kind,
                           uint32_t mode, uint32_t size, uint32_t generation,
                           const uint8_t* name, uint8_t name_len,
                           uint64_t next_cookie);

typedef struct {
    NevfsIo io;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint32_t first_data_block;
    uint32_t num_groups;
    NevfsGroup groups[NEVFS_MAX_GROUPS];

    uint8_t mounted;
    uint8_t failed;
    uint8_t journal_enabled;
    uint8_t journal_replayed;
    uint8_t tx_data_dirty;
    uint8_t deferred_flush;
    uint8_t tx_active;
    uint32_t unflushed_tx;
    uint32_t journal_start;
    uint32_t journal_max_entries;
    uint32_t journal_seq;

    uint32_t tx_count;
    uint32_t tx_blocks[NEVFS_TX_MAX_BLOCKS];
    uint8_t tx_data[NEVFS_TX_MAX_BLOCKS][NEVFS_BLOCK_SIZE];
    uint64_t tx_dirty_groups;
    uint32_t tx_snap_free_blocks;
    uint32_t tx_snap_free_inodes;
    uint16_t tx_snap_group_fb[NEVFS_MAX_GROUPS];
    uint16_t tx_snap_group_fi[NEVFS_MAX_GROUPS];
    uint16_t tx_snap_group_dirs[NEVFS_MAX_GROUPS];
    uint64_t mount_seq;

    /* Metadata group-commit batch buffer (active when deferred_flush != 0). */
    uint32_t gc_count;
    uint8_t gc_data_dirty;
    uint32_t gc_blocks[NEVFS_TX_MAX_BLOCKS];
    uint8_t gc_data[NEVFS_TX_MAX_BLOCKS][NEVFS_BLOCK_SIZE];
    uint64_t dirty_write_seq;
    uint64_t flushed_seq;

    /* Cached indirect/double-indirect block numbers matching indirect_buf/dbl_buf. */
    uint32_t cached_ind_blk;
    uint32_t cached_dbl_blk;

    /* Per-directory first-free-block hint table. */
    uint32_t dir_hint_ino[64];
    uint32_t dir_hint_blk[64];

    /* Persistent scratch buffers inside .bss so no 4 KiB stack arrays exist. */
    uint8_t scratch[NEVFS_BLOCK_SIZE];
    uint8_t scratch2[NEVFS_BLOCK_SIZE];
    uint8_t indirect_buf[NEVFS_BLOCK_SIZE];
    uint8_t dbl_buf[NEVFS_BLOCK_SIZE];
    uint8_t jhdr_buf[NEVFS_BLOCK_SIZE];
} NevfsFs;

typedef int (*NevfsCheckOpenCb)(void* ctx, uint32_t ino, uint32_t gen);

int nevfs_mount(NevfsFs* fs, NevfsIo io, uint64_t total_sectors);
int nevfs_read_inode(NevfsFs* fs, uint32_t ino, NevfsInode* out);
int nevfs_validate_inode(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                         int expected_kind, NevfsInode* out);
int nevfs_read_at_inode(NevfsFs* fs, const NevfsInode* inode,
                        uint64_t offset, uint8_t* out, uint32_t len);
int nevfs_read_at_inode_nocache(NevfsFs* fs, const NevfsInode* inode,
                                uint64_t offset, uint8_t* out, uint32_t len);
int nevfs_read_at(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                  uint64_t offset, uint8_t* out, uint32_t len);
int nevfs_write_at(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                   uint32_t expected_change_gen, uint64_t offset,
                   const uint8_t* data, uint32_t len,
                   uint32_t* new_change_gen_out);
int nevfs_resize(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                 uint32_t expected_change_gen, uint64_t new_size);
int nevfs_set_metadata(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                       uint32_t expected_change_gen,
                       int set_mode, uint32_t mode,
                       int set_uid, uint32_t uid,
                       int set_gid, uint32_t gid,
                       int set_mtime, uint64_t mtime_sec);
int nevfs_set_mode(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                   uint32_t expected_change_gen, uint32_t mode);
int nevfs_set_mtime(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                    uint32_t expected_change_gen, uint64_t mtime_sec);
int nevfs_set_owner(NevfsFs* fs, uint32_t ino, uint32_t expected_gen,
                    uint32_t expected_change_gen, uint32_t uid, int set_uid,
                    uint32_t gid, int set_gid);
int nevfs_dir_lookup_inode(NevfsFs* fs, uint32_t dir_ino,
                           const NevfsInode* dir_inode,
                           const uint8_t* name, uint16_t name_len,
                           uint32_t* child_ino_out,
                           NevfsInode* child_inode_out);
int nevfs_dir_lookup(NevfsFs* fs, uint32_t dir_ino, uint32_t expected_dir_gen,
                     const uint8_t* name, uint16_t name_len,
                     uint32_t* child_ino_out, NevfsInode* child_inode_out);
int nevfs_dir_enumerate(NevfsFs* fs, uint32_t dir_ino,
                        uint32_t expected_dir_gen, uint64_t start_cookie,
                        NevfsEnumCb cb, void* cb_ctx,
                        uint64_t* next_cookie_out);
int nevfs_dir_create(NevfsFs* fs, uint32_t parent_ino,
                     uint32_t expected_parent_gen, const uint8_t* name,
                     uint16_t name_len, uint16_t kind, uint32_t mode,
                     uint32_t* new_ino_out, NevfsInode* new_inode_out);
int nevfs_dir_create_owned(NevfsFs* fs, uint32_t parent_ino,
                           uint32_t expected_parent_gen, const uint8_t* name,
                           uint16_t name_len, uint16_t kind, uint32_t mode,
                           uint16_t uid, uint16_t gid,
                           uint32_t* new_ino_out, NevfsInode* new_inode_out);
int nevfs_dir_symlink_owned(NevfsFs* fs, uint32_t parent_ino,
                            uint32_t expected_parent_gen, const uint8_t* name,
                            uint16_t name_len, const uint8_t* target,
                            uint16_t target_len, uint32_t mode,
                            uint16_t uid, uint16_t gid,
                            uint32_t* new_ino_out, NevfsInode* new_inode_out);
int nevfs_dir_remove(NevfsFs* fs, uint32_t parent_ino,
                     uint32_t expected_parent_gen, const uint8_t* name,
                     uint16_t name_len, uint16_t expected_kind,
                     uint32_t* freed_ino_out);
int nevfs_dir_remove_ex(NevfsFs* fs, uint32_t parent_ino,
                        uint32_t expected_parent_gen, const uint8_t* name,
                        uint16_t name_len, uint16_t expected_kind,
                        int defer_destroy, uint32_t* orphan_ino_out,
                        uint32_t* orphan_gen_out, uint32_t* freed_ino_out);
int nevfs_dir_remove_cb(NevfsFs* fs, uint32_t parent_ino,
                        uint32_t expected_parent_gen, const uint8_t* name,
                        uint16_t name_len, uint16_t expected_kind,
                        NevfsCheckOpenCb check_open, void* check_ctx,
                        uint32_t* orphan_ino_out, uint32_t* orphan_gen_out,
                        uint32_t* freed_ino_out);
int nevfs_reap_orphan(NevfsFs* fs, uint32_t ino, uint32_t expected_gen);
void nevfs_set_deferred_flush(NevfsFs* fs, int enable);
int nevfs_dir_rename(NevfsFs* fs, uint32_t src_dir_ino, uint32_t src_dir_gen,
                     const uint8_t* src_name, uint16_t src_len,
                     uint32_t dst_dir_ino, uint32_t dst_dir_gen,
                     const uint8_t* dst_name, uint16_t dst_len,
                     uint32_t* replaced_freed_ino_out);
int nevfs_dir_link(NevfsFs* fs, uint32_t src_dir_ino, uint32_t src_dir_gen,
                   const uint8_t* src_name, uint16_t src_len,
                   uint32_t dst_dir_ino, uint32_t dst_dir_gen,
                   const uint8_t* dst_name, uint16_t dst_len);
int nevfs_flush_pending(NevfsFs* fs, int sync_disk);
int nevfs_has_pending_dirty(const NevfsFs* fs);
void nevfs_mark_flushed(NevfsFs* fs, uint64_t seq);
int nevfs_sync(NevfsFs* fs);
