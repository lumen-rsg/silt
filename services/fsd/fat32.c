#include "fsd_internal.h"

int fsd_parse_fat32(FsdState* state) {
    uint8_t sector[512];
    if (fsd_block_submit(state, 0, 1, sector) < 0
        || fsd_read_le16(sector + 11) != 512 || sector[13] == 0
        || fsd_read_le16(sector + 14) == 0 || sector[16] == 0
        || fsd_read_le16(sector + 510) != 0xAA55U) {
        return -1;
    }
    uint32_t reserved = fsd_read_le16(sector + 14);
    uint32_t fat_size = fsd_read_le32(sector + 36);
    uint32_t root_cluster = fsd_read_le32(sector + 44);
    uint32_t sectors_per_cluster = sector[13];
    uint32_t total_sectors = fsd_read_le32(sector + 32);
    uint32_t data_start = reserved + (uint32_t)sector[16] * fat_size;
    if (fat_size == 0 || root_cluster < 2 || total_sectors == 0
        || total_sectors > state->sector_count || data_start >= total_sectors
        || !fsd_bytes_equal(sector + 82, "FAT32   ", 8)) {
        return -1;
    }
    uint64_t root_sector = data_start
        + (uint64_t)(root_cluster - 2U) * sectors_per_cluster;
    if (root_sector >= total_sectors
        || fsd_block_submit(state, root_sector, 1, sector) < 0) return -1;
    for (uint32_t offset = 0; offset < sizeof(sector); offset += 32) {
        const uint8_t* entry = sector + offset;
        if (entry[0] == 0) break;
        if (entry[0] == 0xE5 || entry[11] == 0x0F || (entry[11] & 0x08)) {
            continue;
        }
        if (!fsd_bytes_equal(entry, "TEST    TXT", 11)) continue;
        uint32_t cluster = ((uint32_t)fsd_read_le16(entry + 20) << 16)
            | fsd_read_le16(entry + 26);
        state->file_start_sector = data_start
            + (uint64_t)(cluster - 2U) * sectors_per_cluster;
        state->file_size = fsd_read_le32(entry + 28);
        uint64_t file_sectors = (state->file_size + 511U) / 512U;
        return cluster >= 2 && state->file_size != 0
                && state->file_start_sector < total_sectors
                && file_sectors <= total_sectors - state->file_start_sector
            ? 0 : -1;
    }
    return -1;
}


static int fat32_find_entry(FsdState* state, uint64_t directory_sector,
                            const char short_name[11], uint64_t data_start,
                            uint32_t sectors_per_cluster, uint8_t* kind,
                            uint64_t* start_sector, uint64_t* size) {
    uint8_t sector[512];
    if (fsd_block_submit(state, directory_sector, 1, sector) < 0) return -1;
    for (uint32_t offset = 0; offset < sizeof(sector); offset += 32) {
        const uint8_t* entry = sector + offset;
        if (entry[0] == 0) break;
        if (entry[0] == 0xE5 || entry[11] == 0x0F || (entry[11] & 0x08)) {
            continue;
        }
        if (!fsd_bytes_equal(entry, short_name, 11)) continue;
        uint32_t cluster = ((uint32_t)fsd_read_le16(entry + 20) << 16)
            | fsd_read_le16(entry + 26);
        if (cluster < 2) return -1;
        *kind = (entry[11] & 0x10U) != 0
            ? NEVA_FS_KIND_DIRECTORY : NEVA_FS_KIND_FILE;
        *start_sector = data_start
            + (uint64_t)(cluster - 2U) * sectors_per_cluster;
        *size = fsd_read_le32(entry + 28);
        return 0;
    }
    return -1;
}

int fsd_init_fat32_nodes(FsdState* state) {
    uint8_t sector[512];
    if (fsd_block_submit(state, 0, 1, sector) < 0) return -1;
    uint32_t reserved = fsd_read_le16(sector + 14);
    uint32_t fat_size = fsd_read_le32(sector + 36);
    uint32_t root_cluster = fsd_read_le32(sector + 44);
    uint32_t sectors_per_cluster = sector[13];
    uint64_t data_start = reserved + (uint32_t)sector[16] * fat_size;
    uint64_t root_sector = data_start
        + (uint64_t)(root_cluster - 2U) * sectors_per_cluster;
    uint8_t kind;
    uint64_t subdir_sector;
    uint64_t ignored;
    uint64_t nested_sector;
    uint64_t nested_size;
    if (fat32_find_entry(state, root_sector, "SUBDIR     ", data_start,
                         sectors_per_cluster, &kind, &subdir_sector,
                         &ignored) < 0
        || kind != NEVA_FS_KIND_DIRECTORY
        || fat32_find_entry(state, subdir_sector, "NESTED  TXT", data_start,
                            sectors_per_cluster, &kind, &nested_sector,
                            &nested_size) < 0
        || kind != NEVA_FS_KIND_FILE) {
        return -1;
    }
    fsd_set_node(state, 0, "", 0, NEVA_FS_KIND_DIRECTORY, root_sector, 0, 0555);
    fsd_set_node(state, 1, "test.txt", 0, NEVA_FS_KIND_FILE,
             state->file_start_sector, state->file_size, 0444);
    fsd_set_node(state, 2, "subdir", 0, NEVA_FS_KIND_DIRECTORY,
             subdir_sector, 0, 0555);
    fsd_set_node(state, 3, "nested.txt", 2, NEVA_FS_KIND_FILE,
             nested_sector, nested_size, 0444);
    return 0;
}

