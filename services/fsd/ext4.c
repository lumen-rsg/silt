#include "fsd_internal.h"

#define EXT4_EXTENT_MAGIC_STD 0xF30AU
#define EXT4_EXTENT_MAGIC_NEVA 0xA30AU
#define EXT4_INCOMPAT_64BIT 0x80U

static uint64_t ext4_object_id(uint64_t tag, uint32_t ino) {
    return tag | (uint64_t)ino;
}

static int ext4_decode_id(const FsdState* state, uint64_t object_id,
                          uint64_t expected_tag, uint32_t* ino_out) {
    if ((object_id & FSD_NEVFS_TAG_MASK) != expected_tag) return -1;
    uint64_t ino = object_id & ~FSD_NEVFS_TAG_MASK;
    if (ino == 0 || ino > state->ext4.inodes_count) return -1;
    *ino_out = (uint32_t)ino;
    return 0;
}

static int ext4_read_block(FsdState* state, uint64_t block_num,
                           uint8_t out[4096]) {
    const FsdExt4State* e = &state->ext4;
    if (block_num >= e->block_count) return -1;
    uint32_t sectors_per_block = e->block_size / 512U;
    uint64_t start_sector = block_num * sectors_per_block;
    if (start_sector >= state->sector_count
        || sectors_per_block > state->sector_count - start_sector) {
        return -1;
    }
    return fsd_block_submit(state, start_sector, sectors_per_block, out);
}

static int ext4_read_inode(FsdState* state, uint32_t inode_number,
                           uint8_t inode[512]) {
    const FsdExt4State* e = &state->ext4;
    if (inode_number == 0 || inode_number > e->inodes_count
        || e->inodes_per_group == 0 || e->block_size == 0
        || e->inode_size < 128U || e->inode_size > 512U) {
        return -1;
    }
    uint32_t group = (inode_number - 1U) / e->inodes_per_group;
    uint32_t local = (inode_number - 1U) % e->inodes_per_group;
    uint64_t descriptor_byte = (uint64_t)e->gdt_block * (uint64_t)e->block_size
        + (uint64_t)group * (uint64_t)e->desc_size;
    uint64_t descriptor_sector = descriptor_byte / 512ULL;
    uint32_t descriptor_offset = (uint32_t)(descriptor_byte % 512ULL);
    static uint8_t gd_sec[1024];
    uint32_t gd_secs = (descriptor_offset + e->desc_size > 512U) ? 2U : 1U;
    if (descriptor_sector >= state->sector_count
        || gd_secs > state->sector_count - descriptor_sector
        || fsd_block_submit(state, descriptor_sector, gd_secs, gd_sec) < 0) {
        return -1;
    }
    const uint8_t* gd = gd_sec + descriptor_offset;
    uint64_t inode_table = fsd_read_le32(gd + 8U);
    if (e->desc_size >= 64U) {
        inode_table |= (uint64_t)fsd_read_le32(gd + 40U) << 32;
    }
    if (inode_table == 0 || inode_table >= e->block_count) return -1;
    uint64_t inode_byte = inode_table * (uint64_t)e->block_size
        + (uint64_t)local * (uint64_t)e->inode_size;
    uint64_t inode_sector = inode_byte / 512ULL;
    uint32_t inode_off = (uint32_t)(inode_byte % 512ULL);
    uint32_t read_secs = (inode_off + e->inode_size > 512U) ? 2U : 1U;
    static uint8_t raw_sec[1024];
    if (inode_sector >= state->sector_count
        || read_secs > state->sector_count - inode_sector
        || fsd_block_submit(state, inode_sector, read_secs, raw_sec) < 0) {
        return -1;
    }
    memset(inode, 0, 512U);
    memcpy(inode, raw_sec + inode_off, e->inode_size);
    return 0;
}

static uint64_t ext4_inode_size_bytes(const uint8_t inode[512]) {
    uint64_t lo = fsd_read_le32(inode + 4U);
    uint16_t mode = fsd_read_le16(inode);
    if ((mode & 0xF000U) == 0x8000U) {
        uint64_t hi = fsd_read_le32(inode + 108U);
        return lo | (hi << 32);
    }
    return lo;
}

static int ext4_extent_magic_ok(uint16_t magic) {
    return magic == EXT4_EXTENT_MAGIC_STD || magic == EXT4_EXTENT_MAGIC_NEVA;
}

static int ext4_map_block(FsdState* state, const uint8_t inode[512],
                          uint32_t lbn, uint64_t* phys_out) {
    const FsdExt4State* e = &state->ext4;
    *phys_out = 0;

    uint16_t eh_magic = fsd_read_le16(inode + 40U);
    if (ext4_extent_magic_ok(eh_magic)) {
        static uint8_t node_buf[4096];
        const uint8_t* node = inode + 40U;
        uint32_t node_cap = 60U;
        uint16_t depth = fsd_read_le16(node + 6U);
        if (depth > 5U) return -1;

        while (depth > 0) {
            uint16_t entries = fsd_read_le16(node + 2U);
            if (entries == 0 || 12U + (uint32_t)entries * 12U > node_cap) {
                return -1;
            }
            int found = -1;
            for (uint16_t i = 0; i < entries; i++) {
                uint32_t ei_block = fsd_read_le32(node + 12U + i * 12U);
                if (ei_block <= lbn) found = (int)i;
                else break;
            }
            if (found < 0) return 0; // sparse hole before first index
            const uint8_t* idx = node + 12U + (uint32_t)found * 12U;
            uint64_t next_blk = (uint64_t)fsd_read_le32(idx + 4U)
                | ((uint64_t)fsd_read_le16(idx + 8U) << 32);
            if (next_blk == 0 || next_blk >= e->block_count) return -1;
            if (ext4_read_block(state, next_blk, node_buf) < 0) return -1;
            uint16_t child_magic = fsd_read_le16(node_buf);
            uint16_t child_depth = fsd_read_le16(node_buf + 6U);
            if (!ext4_extent_magic_ok(child_magic) || child_depth != depth - 1U) {
                return -1;
            }
            node = node_buf;
            node_cap = e->block_size;
            depth = child_depth;
        }

        uint16_t entries = fsd_read_le16(node + 2U);
        if (12U + (uint32_t)entries * 12U > node_cap) return -1;
        for (uint16_t i = 0; i < entries; i++) {
            const uint8_t* ex = node + 12U + i * 12U;
            uint32_t ee_block = fsd_read_le32(ex + 0U);
            uint16_t ee_len_raw = fsd_read_le16(ex + 4U);
            uint16_t ee_len = ee_len_raw & 0x7FFFU;
            if (ee_len == 0) continue;
            if (lbn >= ee_block && lbn < ee_block + ee_len) {
                if ((ee_len_raw & 0x8000U) != 0) {
                    *phys_out = 0; // unwritten extent reads as zero
                    return 0;
                }
                uint64_t start = (uint64_t)fsd_read_le32(ex + 8U)
                    | ((uint64_t)fsd_read_le16(ex + 6U) << 32);
                uint64_t phys = start + (uint64_t)(lbn - ee_block);
                if (start == 0 || phys >= e->block_count) return -1;
                *phys_out = phys;
                return 0;
            }
        }
        return 0; // hole
    }

    // Legacy direct (0..11) + single indirect (12) fallback
    if (lbn < 12U) {
        uint32_t blk = fsd_read_le32(inode + 40U + lbn * 4U);
        if (blk >= e->block_count) return -1;
        *phys_out = blk;
        return 0;
    }
    uint32_t ptrs = e->block_size / 4U;
    uint32_t ind_idx = lbn - 12U;
    if (ind_idx < ptrs) {
        uint32_t ind_blk = fsd_read_le32(inode + 40U + 12U * 4U);
        if (ind_blk == 0) return 0;
        if (ind_blk >= e->block_count) return -1;
        static uint8_t ind_buf[4096];
        if (ext4_read_block(state, ind_blk, ind_buf) < 0) return -1;
        uint32_t blk = fsd_read_le32(ind_buf + ind_idx * 4U);
        if (blk >= e->block_count) return -1;
        *phys_out = blk;
        return 0;
    }
    return -1;
}

int fsd_parse_ext4(FsdState* state) {
    static uint8_t sb[1024];
    if (fsd_block_submit(state, 2, 2, sb) < 0
        || fsd_read_le16(sb + 56) != 0xEF53U) {
        neva_println("EXT4: superblock FAIL");
        return -1;
    }
    uint32_t log_block_size = fsd_read_le32(sb + 24);
    if (log_block_size > 2U) {
        neva_println("EXT4: geometry FAIL");
        return -1;
    }
    uint32_t block_size = 1024U << log_block_size;
    uint32_t inodes_count = fsd_read_le32(sb + 0);
    uint32_t block_count = fsd_read_le32(sb + 4);
    uint32_t first_data_block = fsd_read_le32(sb + 20);
    uint32_t blocks_per_group = fsd_read_le32(sb + 32);
    uint32_t inodes_per_group = fsd_read_le32(sb + 40);
    uint32_t rev_level = fsd_read_le32(sb + 76);
    uint32_t inode_size = (rev_level == 0) ? 128U : fsd_read_le16(sb + 88);
    uint32_t incompat = fsd_read_le32(sb + 96);
    uint32_t desc_size = ((incompat & EXT4_INCOMPAT_64BIT) != 0
                          && fsd_read_le16(sb + 254) >= 64U)
        ? 64U : 32U;

    if (inode_size < 128U || inode_size > 512U
        || block_count == 0
        || (uint64_t)block_count > state->sector_count / (block_size / 512U)
        || inodes_count < 2U
        || blocks_per_group == 0 || inodes_per_group == 0) {
        neva_println("EXT4: geometry FAIL");
        return -1;
    }

    state->ext4 = (FsdExt4State){
        .block_size = block_size,
        .inode_size = inode_size,
        .block_count = block_count,
        .inodes_count = inodes_count,
        .blocks_per_group = blocks_per_group,
        .inodes_per_group = inodes_per_group,
        .desc_size = desc_size,
        .first_data_block = first_data_block,
        .gdt_block = first_data_block + 1U,
    };
    state->ext4_block_size = block_size;
    state->ext4_inode_size = inode_size;
    state->ext4_block_count = block_count;
    state->ext4_inodes_per_group = inodes_per_group;

    static uint8_t root_inode[512];
    if (ext4_read_inode(state, 2U, root_inode) < 0
        || (fsd_read_le16(root_inode) & 0xF000U) != 0x4000U) {
        neva_println("EXT4: root inode FAIL");
        return -1;
    }
    state->ext4_dynamic = 1;
    return 0;
}

int fsd_init_ext4_nodes(FsdState* state) {
    (void)state;
    return 0;
}

uint64_t fsd_ext4_root_object_id(const FsdState* state) {
    (void)state;
    return ext4_object_id(FSD_EXT4_DIR_TAG, 2U);
}

NevaStatus fsd_ext4_serve_directory(FsdState* state, uint32_t port,
                                    const NevaServiceInvocation* call,
                                    uint32_t* reply_handle) {
    uint32_t dir_ino = 0;
    if (ext4_decode_id(state, call->object_id, FSD_EXT4_DIR_TAG, &dir_ino) < 0) {
        return NEVA_STATUS_STALE;
    }
    static uint8_t dir_inode[512];
    if (ext4_read_inode(state, dir_ino, dir_inode) < 0
        || (fsd_read_le16(dir_inode) & 0xF000U) != 0x4000U) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        NevaDirectoryInfoV1* info = (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = 1,
            .directory_generation = 1,
            .rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA,
            .flags = NEVA_DIRECTORY_INFO_FLAG_HAS_MODE
                | NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER,
            .mode = fsd_read_le16(dir_inode) & 0777U,
            .uid = fsd_read_le16(dir_inode + 2U),
            .gid = fsd_read_le16(dir_inode + 24U),
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_ENUMERATE) {
        if (call->payload_length != sizeof(NevaDirectoryEnumerateV1)
            || !call->handle) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaDirectoryEnumerateV1* request =
            (NevaDirectoryEnumerateV1*)(uintptr_t)call->arg0;
        if (request->magic != NEVA_DIRECTORY_ENUM_MAGIC
            || request->version != NEVA_FILESYSTEM_ABI_VERSION
            || request->size != sizeof(*request)
            || request->entry_capacity == 0
            || request->entry_capacity > NEVA_FS_ENUM_MAX
            || request->data_offset > FSD_DATA_BYTES
            || request->data_length > FSD_DATA_BYTES - request->data_offset
            || (uint32_t)request->entry_capacity * sizeof(NevaDirectoryEntryV1)
                   > request->data_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus shm_status = fsd_shm_validate(
            call->handle, request->data_offset, request->data_length, 1);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;

        uint8_t* output = mapping + request->data_offset;
        uint32_t count = 0;
        uint32_t name_cursor = request->entry_capacity * sizeof(NevaDirectoryEntryV1);
        uint64_t dir_size = ext4_inode_size_bytes(dir_inode);
        uint32_t bs = state->ext4.block_size;
        uint64_t start_cookie = (request->flags & NEVA_ENUM_FLAG_RESTART)
            ? 0 : request->cookie;
        uint64_t dir_blocks = (dir_size + bs - 1ULL) / bs;
        uint64_t start_blk = start_cookie / bs;
        uint32_t start_off = (uint32_t)(start_cookie % bs);
        uint64_t next_cookie = 0;
        int io_err = 0;
        static uint8_t blk_buf[4096];

        for (uint64_t b = start_blk; b < dir_blocks; b++) {
            uint64_t phys = 0;
            if (ext4_map_block(state, dir_inode, (uint32_t)b, &phys) < 0) {
                io_err = 1;
                break;
            }
            if (phys == 0) {
                start_off = 0;
                continue;
            }
            if (ext4_read_block(state, phys, blk_buf) < 0) {
                io_err = 1;
                break;
            }
            int full = 0;
            for (uint32_t off = 0; off + 8U <= bs;) {
                uint32_t e_ino = fsd_read_le32(blk_buf + off);
                uint16_t rec = fsd_read_le16(blk_buf + off + 4U);
                uint8_t nlen = blk_buf[off + 6U];
                if (rec < 8U || rec > bs - off || nlen > rec - 8U) {
                    io_err = 1;
                    break;
                }
                if (off >= start_off && e_ino != 0 && nlen > 0) {
                    const uint8_t* nm = blk_buf + off + 8U;
                    int dot = (nlen == 1U && nm[0] == '.');
                    int dotdot = (nlen == 2U && nm[0] == '.' && nm[1] == '.');
                    if (!dot && !dotdot) {
                        if (count >= request->entry_capacity
                            || name_cursor + nlen > request->data_length) {
                            next_cookie = b * bs + off;
                            full = 1;
                            break;
                        }
                        uint8_t cinode[512];
                        if (ext4_read_inode(state, e_ino, cinode) == 0) {
                            uint16_t fmt = fsd_read_le16(cinode) & 0xF000U;
                            uint8_t is_dir = (fmt == 0x4000U) ? 1U : 0U;
                            NevaDirectoryEntryV1* entry =
                                &((NevaDirectoryEntryV1*)output)[count++];
                            *entry = (NevaDirectoryEntryV1){
                                .object_id = ext4_object_id(
                                    is_dir ? FSD_EXT4_DIR_TAG : FSD_EXT4_FILE_TAG,
                                    e_ino),
                                .object_generation = 1,
                                .kind = is_dir ? NEVA_FS_KIND_DIRECTORY
                                               : NEVA_FS_KIND_FILE,
                                .name_length = nlen,
                                .name_offset = request->data_offset + name_cursor,
                                .rights = is_dir
                                    ? (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE)
                                    : (HANDLE_RIGHT_READ_DATA
                                       | HANDLE_RIGHT_METADATA_READ),
                                .byte_size = is_dir ? 0 : ext4_inode_size_bytes(cinode),
                                .cookie = b * bs + off + rec,
                            };
                            memcpy(output + name_cursor, nm, nlen);
                            name_cursor += nlen;
                        }
                    }
                }
                off += rec;
            }
            if (io_err || full) break;
            start_off = 0;
        }
        request->entry_count = (uint16_t)count;
        request->cookie = next_cookie;
        if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
        return io_err ? NEVA_STATUS_IO : NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_CREATE
        || call->method == DIRECTORY_RPC_REMOVE
        || call->method == DIRECTORY_RPC_RENAME
        || call->method == DIRECTORY_RPC_LINK
        || call->method == DIRECTORY_RPC_SET_METADATA) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method != DIRECTORY_RPC_LOOKUP) return NEVA_STATUS_NOT_SUPPORTED;
    if (call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
    if (request->reserved[1] == FSD_BATCH_LOOKUP_MAGIC) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length == 0
        || request->path_length > NEVA_FS_COMPONENT_MAX
        || call->payload_length != sizeof(*request) + request->path_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const uint8_t* target = (const uint8_t*)request + request->path_offset;
    uint16_t target_len = request->path_length;
    uint64_t dir_size = ext4_inode_size_bytes(dir_inode);
    uint32_t bs = state->ext4.block_size;
    uint64_t dir_blocks = (dir_size + bs - 1ULL) / bs;
    uint32_t found_ino = 0;
    static uint8_t blk_buf[4096];

    for (uint64_t b = 0; b < dir_blocks && found_ino == 0; b++) {
        uint64_t phys = 0;
        if (ext4_map_block(state, dir_inode, (uint32_t)b, &phys) < 0) {
            return NEVA_STATUS_IO;
        }
        if (phys == 0) continue;
        if (ext4_read_block(state, phys, blk_buf) < 0) return NEVA_STATUS_IO;
        for (uint32_t off = 0; off + 8U <= bs;) {
            uint32_t e_ino = fsd_read_le32(blk_buf + off);
            uint16_t rec = fsd_read_le16(blk_buf + off + 4U);
            uint8_t nlen = blk_buf[off + 6U];
            if (rec < 8U || rec > bs - off || nlen > rec - 8U) {
                return NEVA_STATUS_IO;
            }
            if (e_ino != 0 && nlen == target_len
                && memcmp(blk_buf + off + 8U, target, target_len) == 0) {
                found_ino = e_ino;
                break;
            }
            off += rec;
        }
    }
    if (found_ino == 0) return NEVA_STATUS_NOT_FOUND;

    uint8_t child_inode[512];
    if (ext4_read_inode(state, found_ino, child_inode) < 0) {
        return NEVA_STATUS_NOT_FOUND;
    }
    uint16_t fmt = fsd_read_le16(child_inode) & 0xF000U;
    uint8_t is_dir = (fmt == 0x4000U) ? 1U : 0U;
    if (fmt != 0x4000U && fmt != 0x8000U) return NEVA_STATUS_NOT_FOUND;
    if ((request->resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0 && !is_dir) {
        return NEVA_STATUS_NOT_FOUND;
    }
    uint32_t methods = is_dir
        ? fsd_directory_method_mask(state, request->requested_rights)
        : fsd_file_method_mask(state, 1U, request->requested_rights);
    if (!methods) return NEVA_STATUS_ACCESS_DENIED;
    *reply_handle = fsd_mint_object(
        port,
        is_dir ? NEVA_OBJECT_TYPE_DIRECTORY : NEVA_OBJECT_TYPE_REMOTE_FILE,
        is_dir ? NEVA_DIRECTORY_INTERFACE_ID : NEVA_FILE_INTERFACE_ID,
        ext4_object_id(is_dir ? FSD_EXT4_DIR_TAG : FSD_EXT4_FILE_TAG, found_ino),
        methods);
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}

NevaStatus fsd_ext4_serve_file(FsdState* state,
                               const NevaServiceInvocation* call) {
    uint32_t ino = 0;
    if (ext4_decode_id(state, call->object_id, FSD_EXT4_FILE_TAG, &ino) < 0) {
        return NEVA_STATUS_STALE;
    }
    uint8_t inode[512];
    if (ext4_read_inode(state, ino, inode) < 0
        || (fsd_read_le16(inode) & 0xF000U) != 0x8000U) {
        return NEVA_STATUS_STALE;
    }
    uint64_t byte_size = ext4_inode_size_bytes(inode);
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info = (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = 1,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
            .byte_size = byte_size,
            .change_generation = 1,
            .mode = fsd_read_le16(inode) & 0777U,
            .uid = fsd_read_le16(inode + 2U),
            .gid = fsd_read_le16(inode + 24U),
            .link_count = fsd_read_le16(inode + 26U),
            .mtime_sec = fsd_read_le32(inode + 16U),
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_WRITE_AT
        || call->method == REMOTE_FILE_RPC_RESIZE
        || call->method == REMOTE_FILE_RPC_SET_METADATA) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method != REMOTE_FILE_RPC_READ_AT
        || call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags != 0 || io->reserved != 0
        || io->offset > byte_size || io->data_length > byte_size - io->offset
        || io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, io->data_offset, io->data_length, 1);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;

    uint8_t* dst = (uint8_t*)mapping + io->data_offset;
    uint32_t bs = state->ext4.block_size;
    uint32_t done = 0;
    int io_err = 0;
    static uint8_t blk_buf[4096];
    while (done < io->data_length) {
        uint64_t pos = io->offset + done;
        uint32_t lbn = (uint32_t)(pos / bs);
        uint32_t blk_off = (uint32_t)(pos % bs);
        uint32_t chunk = bs - blk_off;
        if (chunk > io->data_length - done) chunk = io->data_length - done;
        uint64_t phys = 0;
        if (ext4_map_block(state, inode, lbn, &phys) < 0) {
            io_err = 1;
            break;
        }
        if (phys == 0) {
            memset(dst + done, 0, chunk);
        } else {
            if (ext4_read_block(state, phys, blk_buf) < 0) {
                io_err = 1;
                break;
            }
            memcpy(dst + done, blk_buf + blk_off, chunk);
        }
        done += chunk;
    }
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return io_err ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}
