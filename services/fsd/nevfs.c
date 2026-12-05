#include "fsd_internal.h"

static int read_nevfs_inode(FsdState* state, uint32_t inode_table,
                            uint32_t inode, uint8_t* output) {
    uint64_t byte_offset = (uint64_t)inode_table * 4096U
        + (uint64_t)(inode - 1U) * 128U;
    uint8_t sector[512];
    if (fsd_block_submit(state, byte_offset / 512U, 1, sector) < 0) return -1;
    memcpy(output, sector + byte_offset % 512U, 128);
    return 0;
}

int fsd_parse_nevfs(FsdState* state) {
    uint8_t block[4096];
    if (state->sector_count <= FSD_JOURNAL_HOME_SECTOR
        || fsd_block_submit(state, 8, 8, block) < 0
        || fsd_read_le32(block) != 0x4E564653U
        || fsd_read_le32(block + 4) != 1U
        || fsd_read_le32(block + 8) != 4096U) {
        return -1;
    }
    uint32_t block_count = fsd_read_le32(block + 12);
    uint32_t inode_count = fsd_read_le32(block + 16);
    uint32_t free_blocks = fsd_read_le32(block + 20);
    uint32_t free_inodes = fsd_read_le32(block + 24);
    uint32_t first_data_block = fsd_read_le32(block + 28);
    if (block_count == 0 || block_count > state->sector_count / 8U
        || inode_count < 2 || first_data_block >= block_count
        || fsd_read_le32(block + 32) != 8192U
        || fsd_read_le32(block + 36) != 2048U
        || fsd_read_le32(block + 40) != 128U) {
        return -1;
    }
    state->tree_reserved = first_data_block >= 83U;
    if (fsd_block_submit(state, 16, 8, block) < 0
        || fsd_read_le16(block + 12) != free_blocks
        || fsd_read_le16(block + 14) != free_inodes) return -1;
    uint32_t inode_table = fsd_read_le32(block + 8);
    if (state->tree_reserved && fsd_read_le32(block) < 83U) return -1;
    if (inode_table >= block_count) return -1;
    uint8_t inode[128];
    if (read_nevfs_inode(state, inode_table, 2, inode) < 0
        || (fsd_read_le16(inode) & 0xF000U) != 0x4000U) {
        return -1;
    }
    uint32_t directory_block = fsd_read_le32(inode + 44);
    if (directory_block >= block_count
        || fsd_block_submit(state, (uint64_t)directory_block * 8U, 8, block) < 0) {
        return -1;
    }
    uint32_t file_inode = 0;
    for (uint32_t offset = 0; offset + 8U <= 4096U;) {
        uint32_t inode_number = fsd_read_le32(block + offset);
        uint16_t record_length = fsd_read_le16(block + offset + 4);
        uint8_t name_length = block[offset + 6];
        if (record_length < 8U || record_length > 4096U - offset
            || name_length > record_length - 8U) {
            return -1;
        }
        if (inode_number != 0 && name_length == 8
            && fsd_bytes_equal(block + offset + 8, "test.txt", 8)) {
            file_inode = inode_number;
            break;
        }
        offset += record_length;
    }
    if (!file_inode
        || read_nevfs_inode(state, inode_table, file_inode, inode) < 0
        || (fsd_read_le16(inode) & 0xF000U) != 0x8000U) {
        return -1;
    }
    state->file_size = fsd_read_le32(inode + 4);
    uint32_t file_block = fsd_read_le32(inode + 44);
    state->file_start_sector = (uint64_t)file_block * 8U;
    return state->file_size != 0 && file_block < block_count ? 0 : -1;
}


static int nevfs_find_entry(FsdState* state, uint32_t inode_table,
                            uint32_t directory_inode, const char* name,
                            uint32_t* inode_number) {
    uint8_t inode[128];
    uint8_t block[4096];
    if (read_nevfs_inode(state, inode_table, directory_inode, inode) < 0
        || (fsd_read_le16(inode) & 0xF000U) != 0x4000U) return -1;
    uint32_t directory_block = fsd_read_le32(inode + 44);
    if (fsd_block_submit(state, (uint64_t)directory_block * 8U, 8, block) < 0) {
        return -1;
    }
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

static int nevfs_node_from_inode(FsdState* state, uint32_t inode_table,
                                 uint32_t inode_number, uint32_t index,
                                 const char* name, uint8_t parent) {
    uint8_t inode[128];
    if (read_nevfs_inode(state, inode_table, inode_number, inode) < 0) return -1;
    uint16_t mode = fsd_read_le16(inode);
    uint8_t kind = (mode & 0xF000U) == 0x4000U
        ? NEVA_FS_KIND_DIRECTORY : NEVA_FS_KIND_FILE;
    fsd_set_node(state, index, name, parent, kind,
             (uint64_t)fsd_read_le32(inode + 44) * 8U,
             fsd_read_le32(inode + 4), mode & 0777U);
    state->nodes[index].generation = fsd_read_le32(inode + 100);
    state->nodes[index].disk_inode = inode_number;
    return 0;
}

static int nevfs_import_tree(FsdState* state, uint32_t inode_table) {
    uint8_t inode[128];
    uint32_t next_node = FSD_DYNAMIC_NODE_BASE;
    uint32_t head = 0;
    uint32_t tail = 1;
    state->import_inodes[0] = 2;
    state->import_nodes[0] = 0;
    while (head < tail) {
        uint32_t directory_inode = state->import_inodes[head];
        uint32_t parent_node = state->import_nodes[head++];
        if (read_nevfs_inode(state, inode_table, directory_inode, inode) < 0
            || (fsd_read_le16(inode) & 0xF000U) != 0x4000U) {
            return -1;
        }
        uint32_t directory_size = fsd_read_le32(inode + 4);
        if (directory_size == 0 || directory_size % sizeof(state->import_block)
                != 0
            || directory_size / sizeof(state->import_block) > 12U) {
            return -1;
        }
        uint32_t block_count = directory_size / sizeof(state->import_block);
        for (uint32_t block_index = 0; block_index < block_count;
             block_index++) {
            uint32_t directory_block = fsd_read_le32(inode + 44 + block_index * 4U);
            if (!directory_block
                || fsd_block_submit(
                       state, (uint64_t)directory_block * 8U, 8,
                       state->import_block) < 0) {
                return -1;
            }
            for (uint32_t offset = 0;
                 offset + 8U <= sizeof(state->import_block);) {
                uint32_t inode_number = fsd_read_le32(state->import_block + offset);
                uint16_t record = fsd_read_le16(state->import_block + offset + 4);
                uint8_t length = state->import_block[offset + 6];
                if (record < 8U
                    || record > sizeof(state->import_block) - offset
                    || length > record - 8U) {
                    return -1;
                }
                const uint8_t* name = state->import_block + offset + 8U;
                int special = length == 1U && name[0] == '.';
                special = special || (length == 2U && name[0] == '.'
                                       && name[1] == '.');
                if (inode_number && !special) {
                    int existing = -1;
                    for (uint32_t node = 1; node < FSD_NODE_MAX; node++) {
                        if (state->nodes[node].active
                            && state->nodes[node].parent == parent_node
                            && state->nodes[node].name_length == length
                            && fsd_bytes_equal(
                                   name, state->nodes[node].name, length)) {
                            existing = (int)node;
                            break;
                        }
                    }
                    uint32_t child_node;
                    if (existing >= 0) {
                        child_node = (uint32_t)existing;
                    } else {
                        if (length == 0 || length >= FSD_NODE_NAME_MAX) {
                            return -1;
                        }
                        if (next_node >= FSD_TREE_NODE_BASE) return 0;
                        child_node = next_node++;
                        char* stored_name = state->node_names[
                            child_node - FSD_DYNAMIC_NODE_BASE];
                        memcpy(stored_name, name, length);
                        stored_name[length] = '\0';
                        if (nevfs_node_from_inode(
                                state, inode_table, inode_number, child_node,
                                stored_name, (uint8_t)parent_node) < 0) {
                            return -1;
                        }
                    }
                    if (state->nodes[child_node].kind
                            == NEVA_FS_KIND_DIRECTORY) {
                        if (tail >= FSD_NODE_MAX) return 0;
                        state->import_inodes[tail] = inode_number;
                        state->import_nodes[tail++] = (uint8_t)child_node;
                    }
                }
                offset += record;
            }
        }
    }
    return 0;
}

int fsd_init_nevfs_nodes(FsdState* state) {
    uint8_t block[4096];
    if (fsd_block_submit(state, 16, 8, block) < 0) return -1;
    uint32_t inode_table = fsd_read_le32(block + 8);
    uint32_t bin;
    uint32_t executable;
    uint32_t etc;
    uint32_t passwd;
    uint32_t shadow;
    uint32_t group;
    uint32_t var;
    uint32_t lib;
    uint32_t shell;
    uint32_t vfs_client;
    uint32_t boot;
    uint32_t boot_etc;
    uint32_t hello;
    if (nevfs_find_entry(state, inode_table, 2, "bin", &bin) < 0
        || nevfs_find_entry(state, inode_table, bin, "true", &executable) < 0
        || nevfs_find_entry(state, inode_table, 2, "etc", &etc) < 0
        || nevfs_find_entry(state, inode_table, etc, "passwd", &passwd) < 0
        || nevfs_find_entry(state, inode_table, etc, "shadow", &shadow) < 0
        || nevfs_find_entry(state, inode_table, etc, "group", &group) < 0
        || nevfs_find_entry(state, inode_table, 2, "var", &var) < 0
        || nevfs_find_entry(state, inode_table, var, "lib", &lib) < 0
        || nevfs_find_entry(state, inode_table, lib, "shell", &shell) < 0
        || nevfs_find_entry(state, inode_table, lib, "vfs-client",
                            &vfs_client) < 0
        || nevfs_find_entry(state, inode_table, 2, "boot", &boot) < 0
        || nevfs_find_entry(state, inode_table, boot, "etc", &boot_etc) < 0
        || nevfs_find_entry(state, inode_table, boot_etc, "hello.txt",
                            &hello) < 0) {
        return -1;
    }
    fsd_set_node(state, 0, "", 0, NEVA_FS_KIND_DIRECTORY, 0, 0, 0755);
    fsd_set_node(state, 1, "test.txt", 0, NEVA_FS_KIND_FILE,
             state->file_start_sector, state->file_size, 0644);
    if (nevfs_node_from_inode(state, inode_table, etc, 2, "etc", 0) < 0
        || nevfs_node_from_inode(
               state, inode_table, passwd, 3, "passwd", 2) < 0
        || nevfs_node_from_inode(state, inode_table, bin, 4, "bin", 0) < 0
        || nevfs_node_from_inode(state, inode_table, executable, 5,
                                 "true", 4) < 0
        || nevfs_node_from_inode(
               state, inode_table, shadow, 7, "shadow", 2) < 0
        || nevfs_node_from_inode(
               state, inode_table, group, 8, "group", 2) < 0
        || nevfs_node_from_inode(state, inode_table, var, 9, "var", 0) < 0
        || nevfs_node_from_inode(state, inode_table, lib, 10, "lib", 9) < 0
        || nevfs_node_from_inode(
               state, inode_table, shell, 11, "shell", 10) < 0
        || nevfs_node_from_inode(
               state, inode_table, vfs_client, 12, "vfs-client", 10) < 0
        || nevfs_node_from_inode(
               state, inode_table, boot, 13, "boot", 0) < 0
        || nevfs_node_from_inode(
               state, inode_table, boot_etc, 14, "etc", 13) < 0
        || nevfs_node_from_inode(
               state, inode_table, hello, 15, "hello.txt", 14) < 0) {
        return -1;
    }
    return nevfs_import_tree(state, inode_table);
}

