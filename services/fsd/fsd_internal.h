#pragma once

#include "libneva.h"

#include "block_service.h"
#include "filesystem_service.h"
#include "fsd_tree.h"
#include "nevfs_rw.h"

#define INITD_CONTROL_READY 1U
#define FSD_QUEUE_DEPTH 8U
#define FSD_DATA_BYTES 4096U
#define FSD_DATA_BYTES_MAX 65536U
#define FSD_MAX_REQUEST_SECTORS 128U
#define FSD_FILE_IO_BYTES 65536U
#define FSD_DIRECTORY_OBJECT_OFFSET 0x100ULL
#define FSD_FILE_OBJECT_OFFSET 0x200ULL
#define FSD_PAGER_OBJECT_OFFSET 0x300ULL
#define FSD_NODE_MAX (FSD_TREE_NODE_BASE + FSD_TREE_NODES)
#define FSD_DYNAMIC_NODE_BASE 16U
#define FSD_NODE_NAME_MAX 64U
#define FSD_OVERLAY_NODE 6U
#define FSD_OVERLAY_PAGE_COUNT 2U
#define FSD_OVERLAY_DATA_MAX (FSD_OVERLAY_PAGE_COUNT * USER_PAGE_SIZE)
#define FSD_PAGER_BINDING_MAX 2048U
#define FSD_PAGER_CONTROL_MAX 256U
#define FSD_NEVFS_TAG_MASK 0xF000000000000000ULL
#define FSD_NEVFS_DIR_TAG 0x1000000000000000ULL
#define FSD_NEVFS_FILE_TAG 0x2000000000000000ULL
#define FSD_NEVFS_PAGER_TAG 0x3000000000000000ULL
#define FSD_PAGE_CACHE_LIMIT 2U
#define FSD_EXECUTABLE_CACHE_LIMIT 64U
#define FSD_JOURNAL_HEADER_SECTOR 24ULL
#define FSD_JOURNAL_PAYLOAD_SECTOR 25ULL
#define FSD_OVERLAY_SECTORS 17U
#define FSD_JOURNAL_HOME_SECTOR \
    (FSD_JOURNAL_PAYLOAD_SECTOR + FSD_OVERLAY_SECTORS)
#define FSD_JOURNAL_MAGIC 0x314A3542U // "B5J1"
#define FSD_OVERLAY_MAGIC 0x31573542U // "B5W1"

typedef enum {
    FSD_FAT32 = 1,
    FSD_EXT4 = 2,
    FSD_NEVFS = 3,
} FsdKind;

typedef struct {
    const char* name;
    uint8_t name_length;
    uint8_t parent;
    uint8_t kind;
    uint8_t active;
    uint64_t start_sector;
    uint64_t size;
    uint32_t mode;
    uint32_t generation;
    uint32_t disk_inode;
} FsdNode;

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t checksum;
    uint16_t data_length;
    uint8_t primary_present;
    uint8_t link_present;
    uint8_t primary_length;
    uint8_t link_length;
    uint8_t parent;
    uint8_t reserved0;
    char primary[32];
    char link[32];
    uint8_t data[FSD_OVERLAY_DATA_MAX];
    uint8_t reserved[428];
} FsdOverlay;

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t payload_checksum;
    uint32_t header_checksum;
    uint8_t reserved[496];
} FsdJournalHeader;

typedef struct {
    uint64_t object_id;
    uint64_t object_generation;
    uint64_t backing_generation;
    uint64_t size_bytes;
    uint64_t last_used_seq;
    uint64_t dirty_generation[FSD_OVERLAY_PAGE_COUNT];
    uint32_t vmo_control;
    uint32_t pager;
    uint32_t node;
    uint32_t inode_generation;
    uint8_t writeback_error_injected;
    uint8_t writeback_delay_injected;
    uint8_t async_batch_delay_injected;
} FsdPagerBinding;

typedef struct {
    uint64_t filesystem_id;
    uint64_t stable_object_id;
    uint64_t backing_generation;
    uint64_t vmo_object_id;
    uint64_t vmo_generation;
    uint64_t page_index;
    uint64_t sequence;
    uint8_t dirty;
    uint8_t valid;
} FsdPageCacheEntry;

_Static_assert(sizeof(FsdOverlay) == FSD_OVERLAY_SECTORS * 512U,
               "FsdOverlay layout changed");
_Static_assert(sizeof(FsdJournalHeader) == 512,
               "FsdJournalHeader layout changed");

typedef struct {
    FsdKind kind;
    uint32_t volume;
    uint32_t system;
    uint32_t queue;
    uint32_t ring_handle;
    uint32_t data_handle;
    uint32_t pager;
    uint32_t exec_pager;
    NevaBlockRingHeaderV1* ring;
    uint8_t* data;
    uint64_t volume_id;
    uint64_t sector_count;
    uint64_t provider_id;
    uint64_t file_start_sector;
    uint64_t file_size;
    uint32_t volume_generation;
    uint32_t max_request_sectors;
    uint32_t data_bytes;
    uint32_t health_generation;
    uint32_t directory_generation;
    FsdNode nodes[FSD_NODE_MAX];
    char node_names[FSD_NODE_MAX - FSD_DYNAMIC_NODE_BASE][FSD_NODE_NAME_MAX];
    uint32_t import_inodes[FSD_NODE_MAX];
    uint8_t import_nodes[FSD_NODE_MAX];
    uint8_t import_block[4096];
    FsdTree tree;
    uint8_t tree_reserved;
    FsdOverlay overlay;
    FsdOverlay journal_payload;
    FsdOverlay journal_home;
    FsdPagerBinding pager_bindings[FSD_PAGER_BINDING_MAX];
    uint64_t pager_use_seq;
    FsdPageCacheEntry page_cache[FSD_PAGE_CACHE_LIMIT];
    uint64_t page_cache_sequence;
    uint64_t page_cache_policy_evictions;
    uint64_t page_cache_busy_victims;
    NevfsFs nevfs;
    uint8_t nevfs_native;
} FsdState;

static inline void fsd_barrier(void) {
    neva_memory_barrier();
}

static inline uint16_t fsd_read_le16(const uint8_t* bytes) {
    return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static inline uint32_t fsd_read_le32(const uint8_t* bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8)
        | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static inline int fsd_bytes_equal(const uint8_t* bytes, const char* text,
                                  size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (bytes[i] != (uint8_t)text[i]) return 0;
    }
    return 1;
}

// block_io.c
int fsd_open_block_queue(FsdState* state);
int fsd_block_transfer(FsdState* state, uint8_t opcode, uint64_t sector,
                       uint32_t sector_count, uint8_t* bytes, uint8_t flags);
int fsd_block_submit(FsdState* state, uint64_t sector, uint32_t sector_count,
                     uint8_t* bytes);
int fsd_block_write(FsdState* state, uint64_t sector, uint32_t sector_count,
                    uint8_t* bytes);
int fsd_block_write_nofua(FsdState* state, uint64_t sector, uint32_t sector_count,
                          uint8_t* bytes);
int fsd_block_extent(FsdState* state, uint8_t opcode, uint64_t sector,
                     uint32_t sector_count, uint8_t* bytes);

// fat32.c
int fsd_parse_fat32(FsdState* state);
int fsd_init_fat32_nodes(FsdState* state);

// ext4.c
int fsd_parse_ext4(FsdState* state);
int fsd_init_ext4_nodes(FsdState* state);

// nevfs.c
void fsd_nevfs_cache_reset(void);
int fsd_parse_nevfs(FsdState* state);
int fsd_init_nevfs_nodes(FsdState* state);
NevaStatus fsd_nevfs_status(int rc);
uint64_t fsd_nevfs_object_id(uint64_t tag, uint32_t ino, uint32_t gen);
int fsd_nevfs_decode_id(uint64_t object_id, uint64_t expected_tag,
                        uint32_t* ino_out, uint32_t* gen_out);

// nodes.c
uint32_t fsd_nevfs_file_method_mask(const NevfsInode* inode,
                                    uint32_t requested_rights);
uint32_t fsd_mint_nevfs_inode(FsdState* state, uint32_t port, uint32_t ino,
                              const NevfsInode* inode,
                              uint32_t requested_rights);

// journal.c
int fsd_journal_flush(FsdState* state);
int fsd_journal_stage(FsdState* state);
int fsd_journal_finish(FsdState* state);
int fsd_journal_commit(FsdState* state);
int fsd_journal_load(FsdState* state);
int fsd_tree_transfer(void* context, int write, uint64_t sector,
                      uint32_t count, void* bytes);
int fsd_tree_flush(void* context);
int fsd_tree_directory(void* context, uint32_t node);
void fsd_tree_publish(FsdState* state);
int fsd_overlay_name_equal(const char stored[32], uint8_t stored_length,
                           const uint8_t* name, uint16_t length);
int fsd_overlay_lookup(FsdState* state, uint32_t parent, const uint8_t* name,
                       uint16_t length);

// main.c
uint32_t fsd_startup_handle(const char* name, uint32_t type);

// nodes.c
void fsd_set_node(FsdState* state, uint32_t index, const char* name,
                  uint8_t parent, uint8_t kind, uint64_t sector,
                  uint64_t size, uint32_t mode);
uint64_t fsd_node_object_id(const FsdState* state, uint32_t node,
                            uint64_t offset);
uint32_t fsd_method_mask(uint32_t first, uint32_t last);
uint32_t fsd_mint_object(uint32_t port, uint32_t type, uint64_t interface_id,
                         uint64_t object_id, uint32_t methods);
NevaStatus fsd_serve_mount(FsdState* state, uint32_t port,
                           const NevaServiceInvocation* call,
                           uint32_t* reply_handle);
int fsd_node_is_executable(const FsdState* state, uint32_t node);
uint32_t fsd_file_method_mask(const FsdState* state, uint32_t node,
                              uint32_t requested_rights);
uint32_t fsd_directory_method_mask(const FsdState* state,
                                   uint32_t requested_rights);
uint32_t fsd_node_identity(const FsdState* state, uint32_t node);
uint32_t fsd_mint_node(FsdState* state, uint32_t port, uint32_t node,
                       uint32_t requested_rights);
int fsd_directory_node(const FsdState* state, uint64_t object_id);
int fsd_file_node(const FsdState* state, uint64_t object_id);
int fsd_find_child(FsdState* state, uint32_t parent, const uint8_t* name,
                   uint16_t length);

// directory.c
int fsd_valid_file_metadata(const NevaServiceInvocation* call,
                            const NevaFileMetadataV1** meta_out);
NevaStatus fsd_apply_nevfs_metadata(FsdState* state, uint32_t ino, uint32_t gen,
                                    const NevfsInode* inode,
                                    const NevaServiceInvocation* call,
                                    const NevaFileMetadataV1* meta);
NevaStatus fsd_serve_directory(FsdState* state, uint32_t port,
                               const NevaServiceInvocation* call,
                               uint32_t* reply_handle);

// file.c
NevaStatus fsd_serve_file(FsdState* state, uint32_t port,
                          const NevaServiceInvocation* call,
                          uint32_t* reply_handle);

// pager.c
void fsd_pager_invalidate_inode(FsdState* state, uint32_t ino);
int fsd_initialize_pager_administration(FsdState* state, uint32_t port);
NevaStatus fsd_serve_pager(FsdState* state, uint32_t port,
                           const NevaServiceInvocation* call,
                           uint32_t* reply_handle);
NevaStatus fsd_serve_page_fault(FsdState* state,
                                const NevaServiceInvocation* call);
