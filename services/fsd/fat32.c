#include "fsd_internal.h"

static uint64_t fat32_cluster_to_sector(const FsdFat32State* fat,
                                        uint32_t cluster) {
    return fat->data_start
        + (uint64_t)(cluster - 2U) * (uint64_t)fat->sectors_per_cluster;
}

static uint32_t fat32_next_cluster(FsdState* state, uint32_t cluster) {
    const FsdFat32State* fat = &state->fat32;
    if (cluster < 2U || cluster >= fat->total_clusters + 2U) return 0U;
    uint64_t fat_offset = (uint64_t)cluster * 4ULL;
    uint64_t fat_sector = (uint64_t)fat->reserved_sectors + (fat_offset / 512ULL);
    uint32_t ent_offset = (uint32_t)(fat_offset % 512ULL);
    if (fat_sector >= fat->data_start || fat_sector >= fat->total_sectors) {
        return 0U;
    }
    const uint8_t* sec = fsd_bcache_get_sector(state, fat_sector);
    if (!sec) return 0U;
    uint32_t next = fsd_read_le32(sec + ent_offset) & 0x0FFFFFFFU;
    if (next >= 0x0FFFFFF8U || next < 2U || next >= fat->total_clusters + 2U) {
        return 0U;
    }
    return next;
}

static uint8_t fat32_ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
}

static int fat32_name_equal_ci(const uint8_t* a, uint16_t alen,
                               const uint8_t* b, uint16_t blen) {
    if (alen != blen) return 0;
    for (uint16_t i = 0; i < alen; i++) {
        if (fat32_ascii_lower(a[i]) != fat32_ascii_lower(b[i])) return 0;
    }
    return 1;
}

static int fat32_valid_component(const uint8_t* name, uint16_t length) {
    if (!name || length == 0 || length > NEVA_FS_COMPONENT_MAX) return 0;
    for (uint16_t i = 0; i < length; i++) {
        if (name[i] < 0x20U || name[i] > 0x7EU
            || name[i] == '/' || name[i] == '\\') {
            return 0;
        }
    }
    if ((length == 1U && name[0] == '.')
        || (length == 2U && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    return 1;
}

static uint8_t fat32_short_checksum(const uint8_t short_name[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1U) ? 0x80U : 0U) + (sum >> 1) + short_name[i]);
    }
    return sum;
}

static uint16_t fat32_format_short_name(const uint8_t entry[32],
                                        uint8_t out[16]) {
    uint16_t nlen = 8U;
    while (nlen > 0 && entry[nlen - 1U] == ' ') nlen--;
    uint16_t elen = 3U;
    while (elen > 0 && entry[8U + elen - 1U] == ' ') elen--;
    uint16_t pos = 0;
    for (uint16_t i = 0; i < nlen; i++) {
        out[pos++] = fat32_ascii_lower(entry[i]);
    }
    if (elen > 0) {
        out[pos++] = '.';
        for (uint16_t i = 0; i < elen; i++) {
            out[pos++] = fat32_ascii_lower(entry[8U + i]);
        }
    }
    return pos;
}

static void fat32_lfn_extract(const uint8_t entry[32], uint8_t out[13],
                              uint8_t* len_out) {
    static const uint8_t offsets[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    uint8_t count = 0;
    for (uint8_t i = 0; i < 13U; i++) {
        uint16_t ch = fsd_read_le16(entry + offsets[i]);
        if (ch == 0x0000U || ch == 0xFFFFU) break;
        out[count++] = (ch < 0x80U && ch >= 0x20U) ? (uint8_t)ch : (uint8_t)'?';
    }
    *len_out = count;
}

static uint32_t fat32_node_bucket(uint8_t is_dir, uint32_t start_cluster,
                                  uint32_t dir_sec_lo, uint16_t dir_off) {
    uint32_t h = is_dir
        ? (start_cluster ^ 0xA5A55A5AU)
        : (dir_sec_lo ^ ((uint32_t)dir_off << 16));
    h *= 2654435761U;
    return (h >> 22) & (FSD_FAT32_HASH_SIZE - 1U);
}

static void fat32_hash_unlink(FsdFat32State* fat, uint32_t slot) {
    FsdFat32Node* n = &fat->nodes[slot];
    if (!n->valid) return;
    uint32_t bucket = fat32_node_bucket(
        n->is_dir, n->start_cluster, n->dir_sector_lo, n->dir_offset);
    int16_t* link = &fat->hash_head[bucket];
    while (*link >= 0) {
        if ((uint32_t)*link == slot) {
            *link = n->next_hash;
            break;
        }
        link = &fat->nodes[*link].next_hash;
    }
    n->next_hash = -1;
}

static uint32_t fat32_intern_node(FsdState* state, uint8_t is_dir,
                                  uint32_t start_cluster, uint32_t dir_sec_lo,
                                  uint16_t dir_off, uint32_t size) {
    FsdFat32State* fat = &state->fat32;
    uint32_t bucket = fat32_node_bucket(
        is_dir, start_cluster, dir_sec_lo, dir_off);
    if (fat->hash_ready) {
        for (int16_t idx = fat->hash_head[bucket]; idx >= 0;
             idx = fat->nodes[idx].next_hash) {
            const FsdFat32Node* n = &fat->nodes[idx];
            if (!n->valid) continue;
            if (is_dir && n->is_dir && start_cluster != 0
                && n->start_cluster == start_cluster) {
                return (uint32_t)idx;
            }
            if (!is_dir && !n->is_dir && n->dir_sector_lo == dir_sec_lo
                && n->dir_offset == dir_off) {
                return (uint32_t)idx;
            }
        }
    }
    uint32_t slot = fat->node_count;
    if (slot >= FSD_FAT32_NODE_MAX) {
        // Round-robin recycle non-root slots (slot 0 is always root)
        slot = 1U + (fat->node_count % (FSD_FAT32_NODE_MAX - 1U));
        if (fat->hash_ready) fat32_hash_unlink(fat, slot);
    }
    fat->node_count++;
    fat->nodes[slot] = (FsdFat32Node){
        .valid = 1,
        .is_dir = is_dir,
        .start_cluster = start_cluster,
        .dir_sector_lo = dir_sec_lo,
        .dir_offset = dir_off,
        .size = size,
        .cur_cluster_idx = 0,
        .cur_cluster = start_cluster,
        .next_hash = -1,
    };
    if (fat->hash_ready) {
        fat->nodes[slot].next_hash = fat->hash_head[bucket];
        fat->hash_head[bucket] = (int16_t)slot;
    }
    return slot;
}

static uint64_t fat32_node_object_id(uint32_t slot, uint8_t is_dir) {
    return (is_dir ? FSD_FAT32_DIR_TAG : FSD_FAT32_FILE_TAG) | (uint64_t)slot;
}

static int fat32_decode_slot(const FsdState* state, uint64_t object_id,
                             uint64_t expected_tag, uint32_t* slot_out) {
    if ((object_id & FSD_NEVFS_TAG_MASK) != expected_tag) return -1;
    uint64_t slot = object_id & ~FSD_NEVFS_TAG_MASK;
    if (slot >= FSD_FAT32_NODE_MAX || !state->fat32.nodes[slot].valid) {
        return -1;
    }
    int want_dir = (expected_tag == FSD_FAT32_DIR_TAG);
    if ((state->fat32.nodes[slot].is_dir != 0) != want_dir) return -1;
    *slot_out = (uint32_t)slot;
    return 0;
}

int fsd_parse_fat32(FsdState* state) {
    fsd_nevfs_cache_reset();
    const uint8_t* sector = fsd_bcache_get_sector(state, 0);
    if (!sector
        || fsd_read_le16(sector + 11) != 512U || sector[13] == 0
        || fsd_read_le16(sector + 14) == 0 || sector[16] == 0
        || fsd_read_le16(sector + 510) != 0xAA55U) {
        return -1;
    }
    uint32_t reserved = fsd_read_le16(sector + 14);
    uint32_t num_fats = sector[16];
    uint32_t fat_size = fsd_read_le32(sector + 36);
    uint32_t root_cluster = fsd_read_le32(sector + 44);
    uint32_t sectors_per_cluster = sector[13];
    uint64_t total_sectors = fsd_read_le32(sector + 32);
    if (total_sectors == 0) total_sectors = fsd_read_le16(sector + 19);
    uint64_t data_start = (uint64_t)reserved
        + (uint64_t)num_fats * (uint64_t)fat_size;
    if (fat_size == 0 || root_cluster < 2U || total_sectors == 0
        || total_sectors > state->sector_count || data_start >= total_sectors
        || !fsd_bytes_equal(sector + 82, "FAT32   ", 8)) {
        return -1;
    }
    uint64_t data_sectors = total_sectors - data_start;
    uint64_t clusters64 = data_sectors / sectors_per_cluster;
    if (clusters64 == 0 || clusters64 > 0x0FFFFFF0ULL
        || root_cluster >= clusters64 + 2ULL) {
        return -1;
    }
    memset(&state->fat32, 0, sizeof(state->fat32));
    state->fat32.reserved_sectors = reserved;
    state->fat32.num_fats = num_fats;
    state->fat32.fat_size = fat_size;
    state->fat32.sectors_per_cluster = sectors_per_cluster;
    state->fat32.root_cluster = root_cluster;
    state->fat32.total_sectors = total_sectors;
    state->fat32.data_start = data_start;
    state->fat32.total_clusters = (uint32_t)clusters64;
    for (uint32_t i = 0; i < FSD_FAT32_HASH_SIZE; i++) {
        state->fat32.hash_head[i] = -1;
    }
    state->fat32.hash_ready = 1;

    uint64_t root_sector = fat32_cluster_to_sector(&state->fat32, root_cluster);
    if (root_sector >= total_sectors
        || !fsd_bcache_get_sector(state, root_sector)) {
        return -1;
    }

    state->fat32.nodes[0] = (FsdFat32Node){
        .valid = 1,
        .is_dir = 1,
        .start_cluster = root_cluster,
        .dir_sector_lo = 0,
        .dir_offset = 0,
        .size = 0,
        .cur_cluster_idx = 0,
        .cur_cluster = root_cluster,
        .next_hash = -1,
    };
    uint32_t root_b = fat32_node_bucket(1U, root_cluster, 0U, 0U);
    state->fat32.hash_head[root_b] = 0;
    state->fat32.node_count = 1;
    state->fat32_dynamic = 1;
    return 0;
}

int fsd_init_fat32_nodes(FsdState* state) {
    (void)state;
    return 0;
}

uint64_t fsd_fat32_root_object_id(const FsdState* state) {
    (void)state;
    return fat32_node_object_id(0U, 1U);
}

typedef int (*Fat32DirCb)(void* ctx, const uint8_t* name, uint16_t name_len,
                          uint8_t is_dir, uint32_t start_cluster,
                          uint32_t size, uint32_t dir_sec_lo, uint16_t dir_off,
                          uint64_t next_cookie);

static int fat32_walk_dir(FsdState* state, uint32_t dir_cluster,
                          uint64_t start_cookie, Fat32DirCb cb, void* ctx,
                          uint64_t* next_cookie_out) {
    const FsdFat32State* fat = &state->fat32;
    uint32_t cluster = dir_cluster;
    uint32_t max_clusters = fat->total_clusters;
    uint64_t entry_index = 0;

    uint8_t lfn_buf[260];
    uint16_t lfn_len = 0;
    uint8_t lfn_checksum = 0;
    uint8_t lfn_expected_seq = 0;
    int lfn_valid = 0;

    if (next_cookie_out) *next_cookie_out = 0;
    for (uint32_t c_iter = 0; cluster >= 2U && c_iter < max_clusters; c_iter++) {
        uint64_t base_sec = fat32_cluster_to_sector(fat, cluster);
        for (uint32_t s = 0; s < fat->sectors_per_cluster; s++) {
            uint64_t cur_sec = base_sec + s;
            if (cur_sec >= fat->total_sectors) return -1;
            const uint8_t* sec = fsd_bcache_get_sector(state, cur_sec);
            if (!sec) return -1;
            for (uint32_t off = 0; off < 512U; off += 32U) {
                const uint8_t* e = sec + off;
                uint64_t this_idx = entry_index++;
                if (e[0] == 0x00U) {
                    if (next_cookie_out) *next_cookie_out = 0;
                    return 0;
                }
                if (e[0] == 0xE5U) {
                    lfn_valid = 0;
                    continue;
                }
                if (e[11] == 0x0FU) {
                    uint8_t seq = e[0];
                    uint8_t ord = seq & 0x1FU;
                    if (ord == 0 || ord > 20U) {
                        lfn_valid = 0;
                        continue;
                    }
                    if ((seq & 0x40U) != 0) {
                        memset(lfn_buf, 0, sizeof(lfn_buf));
                        lfn_checksum = e[13];
                        lfn_expected_seq = ord;
                        lfn_valid = 1;
                    } else if (!lfn_valid || ord != lfn_expected_seq
                               || e[13] != lfn_checksum) {
                        lfn_valid = 0;
                        continue;
                    }
                    uint8_t part[13];
                    uint8_t plen = 0;
                    fat32_lfn_extract(e, part, &plen);
                    uint16_t base_pos = (uint16_t)((ord - 1U) * 13U);
                    if (base_pos + plen <= 255U) {
                        memcpy(lfn_buf + base_pos, part, plen);
                        if ((seq & 0x40U) != 0) lfn_len = (uint16_t)(base_pos + plen);
                    } else {
                        lfn_valid = 0;
                    }
                    if (lfn_expected_seq > 0) lfn_expected_seq--;
                    continue;
                }
                if ((e[11] & 0x08U) != 0) {
                    lfn_valid = 0;
                    continue;
                }

                uint8_t short_buf[16];
                uint16_t short_len = fat32_format_short_name(e, short_buf);
                const uint8_t* name = short_buf;
                uint16_t name_len = short_len;
                if (lfn_valid && lfn_expected_seq == 0 && lfn_len > 0
                    && fat32_short_checksum(e) == lfn_checksum) {
                    name = lfn_buf;
                    name_len = lfn_len;
                }
                lfn_valid = 0;

                if ((name_len == 1U && name[0] == '.')
                    || (name_len == 2U && name[0] == '.' && name[1] == '.')) {
                    continue;
                }
                if (this_idx < start_cookie) continue;

                uint8_t is_dir = (e[11] & 0x10U) != 0 ? 1U : 0U;
                uint32_t cl = ((uint32_t)fsd_read_le16(e + 20) << 16)
                    | (uint32_t)fsd_read_le16(e + 26);
                uint32_t fsize = is_dir ? 0U : fsd_read_le32(e + 28);
                if (is_dir && cl < 2U) cl = fat->root_cluster;

                int cb_rc = cb(ctx, name, name_len, is_dir, cl, fsize,
                               (uint32_t)cur_sec, (uint16_t)off, entry_index);
                if (cb_rc != 0) {
                    if (next_cookie_out) *next_cookie_out = this_idx;
                    return cb_rc;
                }
            }
        }
        cluster = fat32_next_cluster(state, cluster);
    }
    if (next_cookie_out) *next_cookie_out = 0;
    return 0;
}

typedef struct {
    FsdState* state;
    NevaDirectoryEnumerateV1* request;
    uint8_t* output;
    uint32_t count;
    uint32_t name_cursor;
} Fat32EnumCtx;

static int fat32_enum_cb(void* ptr, const uint8_t* name, uint16_t name_len,
                         uint8_t is_dir, uint32_t start_cluster, uint32_t size,
                         uint32_t dir_sec_lo, uint16_t dir_off,
                         uint64_t next_cookie) {
    Fat32EnumCtx* ctx = ptr;
    if (ctx->count >= ctx->request->entry_capacity
        || ctx->name_cursor + name_len > ctx->request->data_length) {
        return 1;
    }
    uint32_t slot = fat32_intern_node(ctx->state, is_dir, start_cluster,
                                      dir_sec_lo, dir_off, size);
    NevaDirectoryEntryV1* entry =
        &((NevaDirectoryEntryV1*)ctx->output)[ctx->count++];
    *entry = (NevaDirectoryEntryV1){
        .object_id = fat32_node_object_id(slot, is_dir),
        .object_generation = 1,
        .kind = is_dir ? NEVA_FS_KIND_DIRECTORY : NEVA_FS_KIND_FILE,
        .name_length = name_len,
        .name_offset = ctx->request->data_offset + ctx->name_cursor,
        .rights = is_dir
            ? (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE)
            : (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ),
        .byte_size = size,
        .cookie = next_cookie,
    };
    memcpy(ctx->output + ctx->name_cursor, name, name_len);
    ctx->name_cursor += name_len;
    return 0;
}

typedef struct {
    const uint8_t* target;
    uint16_t target_len;
    int found;
    uint8_t is_dir;
    uint32_t start_cluster;
    uint32_t size;
    uint32_t dir_sec_lo;
    uint16_t dir_off;
} Fat32LookupCtx;

static int fat32_lookup_cb(void* ptr, const uint8_t* name, uint16_t name_len,
                           uint8_t is_dir, uint32_t start_cluster, uint32_t size,
                           uint32_t dir_sec_lo, uint16_t dir_off,
                           uint64_t next_cookie) {
    (void)next_cookie;
    Fat32LookupCtx* ctx = ptr;
    if (fat32_name_equal_ci(name, name_len, ctx->target, ctx->target_len)) {
        ctx->found = 1;
        ctx->is_dir = is_dir;
        ctx->start_cluster = start_cluster;
        ctx->size = size;
        ctx->dir_sec_lo = dir_sec_lo;
        ctx->dir_off = dir_off;
        return 1;
    }
    return 0;
}

NevaStatus fsd_fat32_serve_directory(FsdState* state, uint32_t port,
                                     const NevaServiceInvocation* call,
                                     uint32_t* reply_handle) {
    uint32_t slot = 0;
    if (fat32_decode_slot(state, call->object_id, FSD_FAT32_DIR_TAG, &slot) < 0) {
        return NEVA_STATUS_STALE;
    }
    const FsdFat32Node* dir = &state->fat32.nodes[slot];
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
            .flags = NEVA_DIRECTORY_INFO_FLAG_HAS_MODE,
            .mode = 0555,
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
            || request->data_offset > FSD_FILE_IO_BYTES
            || request->data_length > FSD_FILE_IO_BYTES - request->data_offset
            || (uint32_t)request->entry_capacity * sizeof(NevaDirectoryEntryV1)
                   > request->data_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus shm_status = fsd_shm_validate(
            call->handle, request->data_offset, request->data_length, 1);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
        Fat32EnumCtx ectx = {
            .state = state,
            .request = request,
            .output = mapping + request->data_offset,
            .count = 0,
            .name_cursor = request->entry_capacity * sizeof(NevaDirectoryEntryV1),
        };
        uint64_t start_cookie = (request->flags & NEVA_ENUM_FLAG_RESTART)
            ? 0 : request->cookie;
        uint64_t next_cookie = 0;
        int wrc = fat32_walk_dir(state, dir->start_cluster, start_cookie,
                                 fat32_enum_cb, &ectx, &next_cookie);
        request->entry_count = (uint16_t)ectx.count;
        request->cookie = next_cookie;
        if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
        return wrc < 0 ? NEVA_STATUS_IO : NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_CREATE
        || call->method == DIRECTORY_RPC_REMOVE
        || call->method == DIRECTORY_RPC_RENAME
        || call->method == DIRECTORY_RPC_LINK
        || call->method == DIRECTORY_RPC_SET_METADATA
        || call->method == DIRECTORY_RPC_SYMLINK) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method == DIRECTORY_RPC_SYNC) {
        return call->payload_length == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->method != DIRECTORY_RPC_LOOKUP) return NEVA_STATUS_NOT_SUPPORTED;
    if (call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
    int batch_lookup = (call->caller_euid == 0U
                        && request->reserved[1] == FSD_BATCH_LOOKUP_MAGIC);
    uint16_t max_path = batch_lookup ? NEVA_FS_PATH_MAX : NEVA_FS_COMPONENT_MAX;
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length == 0
        || request->path_length > max_path
        || call->payload_length != sizeof(*request) + request->path_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    Fat32LookupCtx lctx = { 0 };
    if (batch_lookup) {
        const uint8_t* path = (const uint8_t*)request + request->path_offset;
        uint16_t cursor = 0;
        uint32_t cur_cluster = dir->start_cluster;
        uint32_t comp_seen = 0;
        while (cursor < request->path_length) {
            if (comp_seen >= 32U) return NEVA_STATUS_INVALID_ARGUMENT;
            uint16_t start = cursor;
            while (cursor < request->path_length && path[cursor] != '/') cursor++;
            uint16_t clen = cursor - start;
            if (!fat32_valid_component(path + start, clen)) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            int is_final = (cursor == request->path_length);
            if (!is_final) cursor++;
            if (!is_final && cursor == request->path_length) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            lctx = (Fat32LookupCtx){
                .target = path + start,
                .target_len = clen,
                .found = 0,
            };
            if (fat32_walk_dir(state, cur_cluster, 0,
                               fat32_lookup_cb, &lctx, NULL) < 0) {
                return NEVA_STATUS_IO;
            }
            if (!lctx.found) {
                request->reserved0 = 1U;
                return NEVA_STATUS_NOT_FOUND;
            }
            comp_seen++;
            if (!is_final) {
                if (!lctx.is_dir) {
                    request->reserved0 = 0U;
                    return NEVA_STATUS_NOT_FOUND;
                }
                cur_cluster = lctx.start_cluster;
            }
        }
        if (comp_seen == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    } else {
        lctx = (Fat32LookupCtx){
            .target = (const uint8_t*)request + request->path_offset,
            .target_len = request->path_length,
            .found = 0,
        };
        if (fat32_walk_dir(state, dir->start_cluster, 0,
                           fat32_lookup_cb, &lctx, NULL) < 0) {
            return NEVA_STATUS_IO;
        }
        if (!lctx.found) {
            if (call->caller_euid == 0U) request->reserved0 = 1U;
            return NEVA_STATUS_NOT_FOUND;
        }
    }
    if ((request->resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
        && !lctx.is_dir) {
        request->reserved0 = 0U;
        return NEVA_STATUS_NOT_FOUND;
    }
    uint32_t child_slot = fat32_intern_node(
        state, lctx.is_dir, lctx.start_cluster,
        lctx.dir_sec_lo, lctx.dir_off, lctx.size);
    uint32_t req_rights = request->requested_rights & ~HANDLE_RIGHT_MOUNT_ADMIN;
    uint32_t methods = lctx.is_dir
        ? fsd_directory_method_mask(state, req_rights)
        : fsd_file_method_mask(state, 1U, req_rights);
    if (!methods) return NEVA_STATUS_ACCESS_DENIED;
    *reply_handle = fsd_mint_object(
        port,
        lctx.is_dir ? NEVA_OBJECT_TYPE_DIRECTORY : NEVA_OBJECT_TYPE_REMOTE_FILE,
        lctx.is_dir ? NEVA_DIRECTORY_INTERFACE_ID : NEVA_FILE_INTERFACE_ID,
        fat32_node_object_id(child_slot, lctx.is_dir), methods);
    if (!*reply_handle) return NEVA_STATUS_NO_MEMORY;
    fsd_resolve_write_meta(
        request,
        lctx.is_dir ? NEVA_FS_KIND_DIRECTORY : NEVA_FS_KIND_FILE,
        lctx.is_dir ? 0555U : 0444U,
        0U, 0U, 1U, lctx.size);
    return NEVA_STATUS_OK;
}

static int fat32_read_file_bytes(FsdState* state, FsdFat32Node* node,
                                 uint64_t offset, uint8_t* dst, uint32_t len) {
    const FsdFat32State* fat = &state->fat32;
    if (len == 0) return 0;
    uint32_t cluster_bytes = fat->sectors_per_cluster * 512U;
    uint32_t skip_clusters = (uint32_t)(offset / cluster_bytes);
    uint32_t cluster_off = (uint32_t)(offset % cluster_bytes);

    uint32_t cur_idx = 0U;
    uint32_t cluster = node->start_cluster;
    if (node->cur_cluster >= 2U && skip_clusters >= node->cur_cluster_idx) {
        cur_idx = node->cur_cluster_idx;
        cluster = node->cur_cluster;
    }
    while (cur_idx < skip_clusters) {
        cluster = fat32_next_cluster(state, cluster);
        if (cluster < 2U) return -1;
        cur_idx++;
    }
    node->cur_cluster_idx = cur_idx;
    node->cur_cluster = cluster;

    uint32_t max_req = state->max_request_sectors ? state->max_request_sectors : 8U;
    uint32_t data_secs = (state->data_bytes >= 512U) ? (state->data_bytes / 512U) : 8U;
    if (data_secs < max_req) max_req = data_secs;
    if (max_req == 0U) max_req = 1U;

    uint32_t done = 0;
    while (done < len) {
        if (cluster < 2U) return -1;
        uint32_t sec_idx = cluster_off / 512U;
        uint32_t sec_off = cluster_off % 512U;
        if (sec_off == 0U && (len - done) >= 512U) {
            uint32_t want_secs = (len - done) / 512U;
            if (want_secs > max_req) want_secs = max_req;
            uint64_t run_start_sec = fat32_cluster_to_sector(fat, cluster) + sec_idx;
            uint32_t run_secs = fat->sectors_per_cluster - sec_idx;
            if (run_secs > want_secs) run_secs = want_secs;
            uint32_t next_cl = cluster;
            uint32_t next_cl_idx = cur_idx;
            uint32_t end_sec_idx = sec_idx + run_secs;
            while (run_secs < want_secs && end_sec_idx == fat->sectors_per_cluster) {
                uint32_t adv = fat32_next_cluster(state, next_cl);
                if (adv != next_cl + 1U) break;
                next_cl = adv;
                next_cl_idx++;
                uint32_t add = fat->sectors_per_cluster;
                if (add > want_secs - run_secs) add = want_secs - run_secs;
                run_secs += add;
                end_sec_idx = add;
            }
            if (run_start_sec >= fat->total_sectors
                || run_secs > fat->total_sectors - run_start_sec) {
                return -1;
            }
            if (run_secs == 1U) {
                const uint8_t* sec = fsd_bcache_get_sector(state, run_start_sec);
                if (!sec) return -1;
                memcpy(dst + done, sec, 512U);
            } else {
                if (fsd_block_extent_flags(state, NEVA_BLOCK_OP_READ,
                                           run_start_sec, run_secs,
                                           dst + done, 0U) < 0) {
                    return -1;
                }
            }
            done += run_secs * 512U;
            cluster = next_cl;
            cur_idx = next_cl_idx;
            node->cur_cluster_idx = cur_idx;
            node->cur_cluster = cluster;
            if (end_sec_idx < fat->sectors_per_cluster) {
                cluster_off = end_sec_idx * 512U;
            } else {
                cluster_off = 0U;
                if (done < len) {
                    cluster = fat32_next_cluster(state, cluster);
                    cur_idx++;
                    if (cluster >= 2U) {
                        node->cur_cluster_idx = cur_idx;
                        node->cur_cluster = cluster;
                    }
                }
            }
            continue;
        }
        uint64_t cur_sec = fat32_cluster_to_sector(fat, cluster) + sec_idx;
        if (cur_sec >= fat->total_sectors) return -1;
        const uint8_t* sec = fsd_bcache_get_sector(state, cur_sec);
        if (!sec) return -1;
        uint32_t chunk = 512U - sec_off;
        if (chunk > len - done) chunk = len - done;
        memcpy(dst + done, sec + sec_off, chunk);
        done += chunk;
        cluster_off += chunk;
        if (cluster_off >= cluster_bytes) {
            cluster_off = 0U;
            if (done < len) {
                cluster = fat32_next_cluster(state, cluster);
                cur_idx++;
                if (cluster >= 2U) {
                    node->cur_cluster_idx = cur_idx;
                    node->cur_cluster = cluster;
                }
            }
        }
    }
    return 0;
}

int64_t fsd_fat32_serve_file(FsdState* state,
                             const NevaServiceInvocation* call) {
    uint32_t slot = 0;
    if (fat32_decode_slot(state, call->object_id, FSD_FAT32_FILE_TAG, &slot) < 0) {
        return NEVA_STATUS_STALE;
    }
    FsdFat32Node* node = &state->fat32.nodes[slot];
    if (call->method == REMOTE_FILE_RPC_READLINK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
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
            .byte_size = node->size,
            .change_generation = 1,
            .mode = NEVFS_S_IFREG | 0444U,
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
        || call->payload_length < sizeof(NevaFileIoV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->reserved != 0
        || io->offset > node->size || io->data_length > node->size - io->offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (io->flags == FSD_FILE_IO_FLAG_INLINE) {
        if (call->handle != NEVA_INVALID_HANDLE
            || io->data_region_handle != 0U
            || io->data_offset != sizeof(NevaFileIoV1)
            || io->data_length > FSD_FILE_IO_INLINE_MAX
            || call->payload_length != sizeof(NevaFileIoV1) + io->data_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        int rc = fat32_read_file_bytes(
            state, node, io->offset,
            (uint8_t*)io + sizeof(NevaFileIoV1), io->data_length);
        return rc < 0 ? NEVA_STATUS_IO : NEVA_STATUS_OK;
    }
    if (io->flags != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
    if (call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, io->data_offset, io->data_length, 1);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    int rc = fat32_read_file_bytes(
        state, node, io->offset,
        (uint8_t*)mapping + io->data_offset, io->data_length);
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return rc < 0 ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}
