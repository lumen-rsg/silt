#include "fsd_internal.h"

int fsd_parse_ext4(FsdState* state) {
    uint8_t block[1024];
    if (fsd_block_submit(state, 2, 2, block) < 0
        || fsd_read_le16(block + 56) != 0xEF53U) {
        neva_println("B5_EXT4: superblock FAIL");
        return -1;
    }
    uint32_t block_size = 1024U << fsd_read_le32(block + 24);
    uint32_t inode_size = fsd_read_le16(block + 88);
    uint32_t block_count = fsd_read_le32(block + 4);
    uint32_t blocks_per_group = fsd_read_le32(block + 32);
    uint32_t inodes_per_group = fsd_read_le32(block + 40);
    uint32_t incompat = fsd_read_le32(block + 96);
    if (block_size != 1024U || inode_size < 128U || inode_size > 512U) {
        neva_println("B5_EXT4: geometry FAIL");
        return -1;
    }
    if (block_count == 0 || block_count > state->sector_count / 2U
        || blocks_per_group == 0 || inodes_per_group < 3
        || incompat != 0x40U) {
        neva_println("B5_EXT4: feature FAIL");
        return -1;
    }
    if (fsd_block_submit(state, 4, 2, block) < 0) {
        neva_println("B5_EXT4: group FAIL");
        return -1;
    }
    uint32_t inode_table = fsd_read_le32(block + 8);
    uint64_t inode_byte = (uint64_t)inode_table * block_size
        + 2ULL * inode_size;
    uint64_t inode_sector = inode_byte / 512U;
    if (inode_table >= block_count || inode_sector >= state->sector_count
        || fsd_block_submit(state, inode_sector, 1, block) < 0
        || (fsd_read_le16(block) & 0xF000U) != 0x8000U
        || fsd_read_le16(block + 40) != 0xA30AU
        || fsd_read_le16(block + 42) != 1U
        || fsd_read_le16(block + 46) != 0U) {
        neva_println("B5_EXT4: inode FAIL");
        return -1;
    }
    state->file_size = fsd_read_le32(block + 4);
    uint64_t physical_block = fsd_read_le32(block + 60)
        | ((uint64_t)fsd_read_le16(block + 58) << 32);
    state->file_start_sector = physical_block * (block_size / 512U);
    if (state->file_size == 0 || physical_block == 0
        || physical_block >= block_count
        || state->file_start_sector >= state->sector_count) {
        neva_println("B5_EXT4: extent FAIL");
        return -1;
    }
    return 0;
}


static int ext4_read_inode(FsdState* state, uint32_t inode_number,
                           uint8_t inode[512]) {
    uint8_t block[1024];
    if (fsd_block_submit(state, 2, 2, block) < 0) return -1;
    uint32_t block_size = 1024U << fsd_read_le32(block + 24);
    uint32_t inode_size = fsd_read_le16(block + 88);
    uint32_t inodes_per_group = fsd_read_le32(block + 40);
    uint32_t group = (inode_number - 1U) / inodes_per_group;
    uint32_t local = (inode_number - 1U) % inodes_per_group;
    uint64_t descriptor_byte = 2048ULL + (uint64_t)group * 32U;
    if (fsd_block_submit(state, descriptor_byte / 512U, 1, block) < 0) return -1;
    uint32_t inode_table = fsd_read_le32(block + descriptor_byte % 512U + 8U);
    uint64_t inode_byte = (uint64_t)inode_table * block_size
        + (uint64_t)local * inode_size;
    if (inode_size > 512U
        || fsd_block_submit(state, inode_byte / 512U, 1, inode) < 0
        || inode_byte % 512U + inode_size > 512U) {
        return -1;
    }
    if (inode_byte % 512U != 0) {
        memmove(inode, inode + inode_byte % 512U, inode_size);
    }
    return 0;
}

static int ext4_find_entry(FsdState* state, uint32_t directory_inode,
                           const char* name, uint32_t* inode_number) {
    uint8_t inode[512];
    uint8_t block[1024];
    if (ext4_read_inode(state, directory_inode, inode) < 0
        || fsd_read_le16(inode + 40) != 0xA30AU) return -1;
    uint64_t physical = fsd_read_le32(inode + 60)
        | ((uint64_t)fsd_read_le16(inode + 58) << 32);
    if (fsd_block_submit(state, physical * 2U, 2, block) < 0) return -1;
    size_t wanted = strlen(name);
    for (uint32_t offset = 0; offset + 8U <= sizeof(block);) {
        uint32_t number = fsd_read_le32(block + offset);
        uint16_t record = fsd_read_le16(block + offset + 4);
        uint8_t length = block[offset + 6];
        if (record < 8U || record > sizeof(block) - offset
            || length > record - 8U) return -1;
        if (number && length == wanted
            && fsd_bytes_equal(block + offset + 8, name, wanted)) {
            *inode_number = number;
            return 0;
        }
        offset += record;
    }
    return -1;
}

int fsd_init_ext4_nodes(FsdState* state) {
    uint32_t subdir_inode;
    uint32_t nested_inode;
    uint8_t inode[512];
    if (ext4_find_entry(state, 2, "subdir", &subdir_inode) < 0
        || ext4_find_entry(state, subdir_inode, "nested.txt", &nested_inode) < 0
        || ext4_read_inode(state, nested_inode, inode) < 0) return -1;
    uint64_t physical = fsd_read_le32(inode + 60)
        | ((uint64_t)fsd_read_le16(inode + 58) << 32);
    fsd_set_node(state, 0, "", 0, NEVA_FS_KIND_DIRECTORY, 0, 0, 0555);
    fsd_set_node(state, 1, "test.txt", 0, NEVA_FS_KIND_FILE,
             state->file_start_sector, state->file_size, 0444);
    fsd_set_node(state, 2, "subdir", 0, NEVA_FS_KIND_DIRECTORY, 0, 0, 0555);
    fsd_set_node(state, 3, "nested.txt", 2, NEVA_FS_KIND_FILE,
             physical * 2U, fsd_read_le32(inode + 4), 0444);
    return 0;
}

