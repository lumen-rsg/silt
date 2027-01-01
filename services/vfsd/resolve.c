#include "vfsd_internal.h"

NevaServiceResult vfsd_service_call(
        uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
        uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    // Only retry transient ServicePort queue saturation (LIMIT_REACHED /
    // WOULD_BLOCK on read/lookup/health calls). Prefer short yields to drain
    // microsecond bursts without stalling single-threaded vfsd in sys_sleep(1),
    // and cap total sleep fallback at 4 ms instead of 112 ms.
    for (uint32_t attempt = 0; attempt < 36U; attempt++) {
        NevaServiceResult res = sys_service_call(
            remote, method, arg0, arg1, transfer_handle,
            payload_length, deadline);
        if (res.status != NEVA_STATUS_LIMIT_REACHED
            && res.status != NEVA_STATUS_WOULD_BLOCK) {
            return res;
        }
        if (attempt < 32U) sys_yield();
        else sys_sleep(1);
    }
    return sys_service_call(
        remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline);
}

static void vfsd_mount_release_epoch(VfsMount* mount) {
    if (!mount) return;
    if (mount->epoch_shm_handle != NEVA_INVALID_HANDLE) {
        if (mount->epoch_page != NULL) {
            (void)sys_shm_unmap(mount->epoch_shm_handle);
        } else {
            (void)sys_handle_close(mount->epoch_shm_handle);
        }
        mount->epoch_shm_handle = NEVA_INVALID_HANDLE;
        mount->epoch_page = NULL;
    }
}

static void vfsd_mount_attach_epoch(VfsMount* mount, uint32_t shm_handle,
                                    uint64_t info_reserved) {
    vfsd_mount_release_epoch(mount);
    if (shm_handle == NEVA_INVALID_HANDLE) return;
    if (info_reserved != VFSD_EPOCH_SHM_REQ_MAGIC) {
        (void)sys_handle_close(shm_handle);
        return;
    }
    if (vfsd_shm_validate(shm_handle, 0, sizeof(VfsFsdEpochPageV1), 0)
        != NEVA_STATUS_OK) {
        (void)sys_handle_close(shm_handle);
        return;
    }
    void* mapped = sys_shm_map(shm_handle);
    if (!mapped || mapped == (void*)-1) {
        (void)sys_handle_close(shm_handle);
        return;
    }
    const VfsFsdEpochPageV1* page = (const VfsFsdEpochPageV1*)mapped;
    if (__atomic_load_n(&page->magic, __ATOMIC_ACQUIRE) != VFSD_EPOCH_PAGE_MAGIC
        || __atomic_load_n(&page->version, __ATOMIC_ACQUIRE)
               != VFSD_EPOCH_PAGE_VERSION) {
        (void)sys_shm_unmap(shm_handle);
        return;
    }
    mount->epoch_shm_handle = shm_handle;
    mount->epoch_page = page;
    mount->last_seen_dac_epoch = __atomic_load_n(&page->dac_epoch,
                                                 __ATOMIC_ACQUIRE);
}

static void vfsd_mount_probe_epoch(VfsMount* mount) {
    if (!mount || !mount->provider || mount->epoch_page != NULL) return;
    NevaMountProviderInfoV1 info = {
        .reserved = VFSD_EPOCH_SHM_REQ_MAGIC,
    };
    NevaServiceResult qres = vfsd_service_call(
        mount->provider, MOUNT_PROVIDER_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE);
    if (qres.status == NEVA_STATUS_OK
        && info.magic == NEVA_MOUNT_PROVIDER_MAGIC) {
        vfsd_mount_attach_epoch(mount, qres.handle, info.reserved);
    } else if (qres.handle) {
        (void)sys_handle_close(qres.handle);
    }
}

int vfsd_provider_probe(VfsMount* mount) {
    NevaRemoteObjectInfoV2 remote;
    NevaMountProviderInfoV1 info = {
        .reserved = (mount == &g_mounts[2]) ? VFSD_EPOCH_SHM_REQ_MAGIC : 0ULL,
    };
    NevaMountHealthV1 health;
    if ((NevaStatus)(int64_t)sys_rpc(
            mount->provider, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_MOUNT_PROVIDER_INTERFACE_ID) {
        return -1;
    }
    NevaServiceResult qres = sys_service_call(
        mount->provider, MOUNT_PROVIDER_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE);
    if (qres.status != NEVA_STATUS_OK
        || info.magic != NEVA_MOUNT_PROVIDER_MAGIC) {
        if (qres.handle) (void)sys_handle_close(qres.handle);
        return -1;
    }
    mount->read_only = (uint8_t)((info.flags & NEVA_MOUNT_FLAG_READ_ONLY) != 0);
    vfsd_mount_attach_epoch(mount, qres.handle, info.reserved);
    if (sys_service_call(
            mount->provider, MOUNT_PROVIDER_RPC_HEALTH,
            (uint64_t)(uintptr_t)&health, 0, 0, sizeof(health),
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || health.state != NEVA_MOUNT_HEALTH_READY) {
        vfsd_mount_release_epoch(mount);
        return -1;
    }
    mount->provider_id = remote.object_id;
    mount->root_object_id = info.root_object_id;
    mount->local_ns_epoch = 1U;
    mount->local_dac_epoch = 1U;
    return 0;
}

int vfsd_split_path(const NevaFsResolveV1* request, uint32_t payload_length,
                    VfsComponent components[VFSD_COMPONENT_MAX],
                    uint32_t* component_count) {
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length == 0
        || request->path_length > NEVA_FS_PATH_MAX
        || payload_length != sizeof(*request) + request->path_length
        || request->start_handle != 0 || request->open_flags != 0
        || request->expected_namespace_generation != 1
        || (request->resolve_flags & ~NEVA_RESOLVE_FLAGS_MASK) != 0
        || (request->open_flags & ~NEVA_OPEN_FLAGS_MASK) != 0) {
        return -1;
    }
    const uint8_t* path = (const uint8_t*)request + request->path_offset;
    if (path[0] == '/' && (request->resolve_flags & NEVA_RESOLVE_FLAG_BENEATH)) {
        return -1;
    }
    uint32_t count = 0;
    uint16_t cursor = 0;
    while (cursor < request->path_length) {
        while (cursor < request->path_length && path[cursor] == '/') cursor++;
        if (cursor == request->path_length) break;
        uint16_t start = cursor;
        while (cursor < request->path_length && path[cursor] != '/') {
            if (path[cursor] < 0x20U || path[cursor] > 0x7EU
                || path[cursor] == '\\') return -1;
            cursor++;
        }
        uint16_t length = cursor - start;
        if (length == 1 && path[start] == '.') continue;
        if (length == 2 && path[start] == '.' && path[start + 1] == '.') {
            return -1;
        }
        if (length > NEVA_FS_COMPONENT_MAX || count == VFSD_COMPONENT_MAX) {
            return -1;
        }
        components[count++] = (VfsComponent){
            .bytes = path + start,
            .length = length,
        };
    }
    *component_count = count;
    return count == 0 ? -1 : 0;
}

static int split_manifest_path(InitStringRef reference,
                               VfsComponent components[VFSD_COMPONENT_MAX],
                               uint32_t* component_count) {
    const char* path = init_manifest_string(&g_manifest, reference);
    if (!path || path[0] != '/') return -1;
    uint32_t count = 0;
    uint16_t cursor = 1;
    while (cursor < reference.length) {
        uint16_t start = cursor;
        while (cursor < reference.length && path[cursor] != '/') cursor++;
        if (cursor == start || count == VFSD_COMPONENT_MAX) return -1;
        components[count++] = (VfsComponent){
            .bytes = (const uint8_t*)path + start,
            .length = cursor - start,
        };
        cursor++;
    }
    *component_count = count;
    return 0;
}

static int component_equal(const VfsComponent* left,
                           const VfsComponent* right) {
    return left->length == right->length
        && bytes_equal(left->bytes, (const char*)right->bytes, left->length);
}

typedef struct {
    const InitFsRule* rule;
    VfsComponent target[VFSD_COMPONENT_MAX];
    VfsComponent source[VFSD_COMPONENT_MAX];
    uint32_t first_comp_hash;
    uint8_t target_count;
    uint8_t source_count;
    uint8_t is_identity;
    uint8_t source_valid;
} VfsIndexedRule;

static VfsIndexedRule* g_indexed_rules;
static uint16_t g_unit_rule_offset[INITD_MAX_UNITS];
static uint16_t g_unit_rule_count[INITD_MAX_UNITS];
static VfsUnitQueryMeta g_unit_query_meta[INITD_MAX_UNITS];

void vfsd_init_rule_index(void) {
    memset(g_unit_rule_offset, 0, sizeof(g_unit_rule_offset));
    memset(g_unit_rule_count, 0, sizeof(g_unit_rule_count));
    memset(g_unit_query_meta, 0, sizeof(g_unit_query_meta));

    uint16_t unit_limit = g_manifest.unit_count;
    if (unit_limit > INITD_MAX_UNITS) unit_limit = INITD_MAX_UNITS;
    for (uint16_t u = 0; u < unit_limit; u++) {
        if (g_manifest.units[u].kind != INIT_UNIT_SERVICE) continue;
        if (g_manifest.units[u].root_mode == INIT_ROOT_SYSTEM_RO) {
            g_unit_query_meta[u].rights |= VFSD_SYSTEM_RO_RIGHTS;
            g_unit_query_meta[u].mount_count++;
            g_unit_query_meta[u].has_nevfs_root = 1U;
        }
        if (g_manifest.units[u].private_tmp) {
            g_unit_query_meta[u].rights |= VFSD_WRITABLE_RIGHTS;
            g_unit_query_meta[u].mount_count++;
            g_unit_query_meta[u].grant_count++;
        }
    }

    uint16_t limit = g_manifest.fs_rule_count;
    if (limit > INITD_MAX_FS_RULES) limit = INITD_MAX_FS_RULES;
    uint16_t counts[INITD_MAX_UNITS] = { 0 };
    uint32_t total_valid = 0U;
    for (uint16_t i = 0; i < limit; i++) {
        uint16_t u = g_manifest.fs_rules[i].unit;
        if (u < unit_limit && g_manifest.units[u].kind == INIT_UNIT_SERVICE) {
            g_unit_query_meta[u].rights |= g_manifest.fs_rules[i].rights
                & VFSD_NAMESPACE_RIGHTS_MASK;
            g_unit_query_meta[u].mount_count++;
            g_unit_query_meta[u].grant_count++;
            g_unit_query_meta[u].has_nevfs_root = 1U;
        }
        VfsComponent tmp[VFSD_COMPONENT_MAX];
        uint32_t tcount = 0U;
        if (u < INITD_MAX_UNITS
            && split_manifest_path(g_manifest.fs_rules[i].target,
                                   tmp, &tcount) == 0
            && tcount > 0U) {
            counts[u]++;
            total_valid++;
        }
    }
    if (total_valid == 0U) return;

    g_indexed_rules = (VfsIndexedRule*)vfsd_mmap_anon(
        total_valid * sizeof(VfsIndexedRule));
    if (!g_indexed_rules) sys_exit(1);

    uint16_t cursor = 0U;
    for (uint16_t u = 0; u < INITD_MAX_UNITS; u++) {
        g_unit_rule_offset[u] = cursor;
        cursor = (uint16_t)(cursor + counts[u]);
    }

    uint16_t filled[INITD_MAX_UNITS] = { 0 };
    for (uint16_t i = 0; i < limit; i++) {
        const InitFsRule* rule = &g_manifest.fs_rules[i];
        uint16_t u = rule->unit;
        if (u >= INITD_MAX_UNITS) continue;
        VfsIndexedRule entry;
        memset(&entry, 0, sizeof(entry));
        uint32_t tcount = 0U;
        if (split_manifest_path(rule->target, entry.target, &tcount) != 0
            || tcount == 0U) {
            continue;
        }
        entry.rule = rule;
        entry.target_count = (uint8_t)tcount;
        entry.first_comp_hash = vfsd_fnv1a_32(
            entry.target[0].bytes, entry.target[0].length);
        uint32_t scount = 0U;
        if (split_manifest_path(rule->source, entry.source, &scount) == 0) {
            entry.source_count = (uint8_t)scount;
            entry.source_valid = 1U;
            if (scount == tcount) {
                int same = 1;
                for (uint32_t p = 0; p < tcount; p++) {
                    if (!component_equal(&entry.target[p], &entry.source[p])) {
                        same = 0;
                        break;
                    }
                }
                entry.is_identity = (uint8_t)same;
            }
        }
        // Stable descending insertion sort by target_count so first match wins
        // while preserving manifest tie-breaking order.
        uint16_t start = g_unit_rule_offset[u];
        uint16_t pos = (uint16_t)(start + filled[u]);
        while (pos > start
               && g_indexed_rules[pos - 1U].target_count < entry.target_count) {
            g_indexed_rules[pos] = g_indexed_rules[pos - 1U];
            pos--;
        }
        g_indexed_rules[pos] = entry;
        filled[u]++;
    }
    for (uint16_t u = 0; u < INITD_MAX_UNITS; u++) {
        g_unit_rule_count[u] = filled[u];
    }
}

void vfsd_unit_query_meta(uint16_t unit, VfsUnitQueryMeta* out) {
    if (!out) return;
    if (unit < INITD_MAX_UNITS) {
        *out = g_unit_query_meta[unit];
    } else {
        *out = (VfsUnitQueryMeta){ 0 };
    }
}

static const VfsIndexedRule* matching_rule(
        uint16_t unit, const VfsComponent path[VFSD_COMPONENT_MAX],
        uint32_t count) {
    if (!g_indexed_rules || unit >= INITD_MAX_UNITS || count == 0U) return NULL;
    uint16_t rcount = g_unit_rule_count[unit];
    if (rcount == 0U) return NULL;
    uint32_t first_hash = vfsd_fnv1a_32(path[0].bytes, path[0].length);
    const VfsIndexedRule* rules = &g_indexed_rules[g_unit_rule_offset[unit]];
    for (uint16_t i = 0; i < rcount; i++) {
        const VfsIndexedRule* r = &rules[i];
        if ((uint32_t)r->target_count > count
            || r->first_comp_hash != first_hash) {
            continue;
        }
        int matches = 1;
        for (uint32_t part = 0; part < r->target_count; part++) {
            if (!component_equal(&path[part], &r->target[part])) {
                matches = 0;
                break;
            }
        }
        if (matches) return r;
    }
    return NULL;
}

static VfsMount* find_mount(const VfsComponent* component) {
    for (uint32_t i = 0; i < VFSD_MOUNT_MAX; i++) {
        if (component->length == g_mounts[i].name_length
            && bytes_equal(component->bytes, g_mounts[i].name,
                           component->length)) return &g_mounts[i];
    }
    return NULL;
}

typedef struct {
    uint8_t valid;
    uint8_t kind;
    uint16_t mode;
    uint16_t uid;
    uint16_t gid;
    uint32_t change_gen;
    uint32_t size_lo32;
} VfsLookupMeta;

static void vfsd_decode_lookup_meta(const NevaFsResolveV1* lookup,
                                    VfsLookupMeta* out) {
    if (!out) return;
    if ((lookup->reserved[0] >> 48) == VFSD_LOOKUP_META_MAGIC) {
        out->valid = 1U;
        out->kind = (uint8_t)((lookup->reserved[0] >> 44) & 0xFU);
        out->mode = (uint16_t)((lookup->reserved[0] >> 32) & 0xFFFU);
        out->uid = (uint16_t)((lookup->reserved[0] >> 16) & 0xFFFFU);
        out->gid = (uint16_t)(lookup->reserved[0] & 0xFFFFU);
        out->change_gen = (uint32_t)(lookup->reserved[1] >> 32);
        out->size_lo32 = (uint32_t)(lookup->reserved[1] & 0xFFFFFFFFU);
    } else {
        out->valid = 0U;
    }
}

static NevaStatus provider_lookup_ex(uint32_t directory,
                                     const VfsComponent* component,
                                     uint32_t requested_rights,
                                     uint32_t resolve_flags,
                                     int delegate_cred,
                                     uint16_t caller_euid,
                                     uint16_t caller_egid,
                                     uint32_t* result_handle,
                                     VfsLookupMeta* meta_out,
                                     uint8_t* not_found_world_exec_out) {
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_COMPONENT_MAX];
    NevaFsResolveV1* lookup = (NevaFsResolveV1*)payload;
    *lookup = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*lookup),
        .path_offset = sizeof(*lookup),
        .path_length = component->length,
        .resolve_flags = resolve_flags,
        .requested_rights = requested_rights,
    };
    if (delegate_cred) {
        lookup->reserved[0] = (VFSD_DELEGATED_CRED_MAGIC << 32)
            | ((uint64_t)caller_euid << 16)
            | (uint64_t)caller_egid;
    }
    memcpy(payload + sizeof(*lookup), component->bytes, component->length);
    NevaServiceResult result = vfsd_service_call(
        directory, DIRECTORY_RPC_LOOKUP, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*lookup) + component->length, NEVA_DEADLINE_INFINITE);
    if (meta_out) meta_out->valid = 0U;
    if (not_found_world_exec_out) *not_found_world_exec_out = 0U;
    if (result.status != NEVA_STATUS_OK) {
        if (result.status == NEVA_STATUS_NOT_FOUND && not_found_world_exec_out) {
            *not_found_world_exec_out = (uint8_t)((lookup->reserved0 & 1U) != 0);
        }
        return result.status;
    }
    if (!result.handle) return NEVA_STATUS_BAD_STATE;
    vfsd_decode_lookup_meta(lookup, meta_out);
    *result_handle = result.handle;
    return NEVA_STATUS_OK;
}

static NevaStatus provider_lookup_batch(
        uint32_t directory,
        const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t start_idx, uint32_t count,
        uint32_t requested_rights, uint32_t resolve_flags,
        int delegate_cred,
        uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* result_handle,
        VfsLookupMeta* meta_out,
        uint8_t* not_found_world_exec_out,
        uint8_t* hit_symlink_out) {
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    uint32_t pos = 0;
    for (uint32_t i = start_idx; i < count; i++) {
        if (i > start_idx) {
            if (pos + 1U > NEVA_FS_PATH_MAX) return NEVA_STATUS_INVALID_ARGUMENT;
            payload[sizeof(NevaFsResolveV1) + pos++] = '/';
        }
        if (pos + components[i].length > NEVA_FS_PATH_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        memcpy(payload + sizeof(NevaFsResolveV1) + pos,
               components[i].bytes, components[i].length);
        pos += components[i].length;
    }
    if (pos == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaFsResolveV1* lookup = (NevaFsResolveV1*)payload;
    *lookup = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*lookup),
        .path_offset = sizeof(*lookup),
        .path_length = (uint16_t)pos,
        .resolve_flags = resolve_flags,
        .requested_rights = requested_rights,
    };
    if (delegate_cred) {
        lookup->reserved[0] = (VFSD_DELEGATED_CRED_MAGIC << 32)
            | ((uint64_t)caller_euid << 16)
            | (uint64_t)caller_egid;
    }
    lookup->reserved[1] = VFSD_BATCH_LOOKUP_MAGIC;
    NevaServiceResult result = vfsd_service_call(
        directory, DIRECTORY_RPC_LOOKUP, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*lookup) + pos, NEVA_DEADLINE_INFINITE);
    if (meta_out) meta_out->valid = 0U;
    if (not_found_world_exec_out) *not_found_world_exec_out = 0U;
    if (hit_symlink_out) *hit_symlink_out = 0U;
    if (result.status != NEVA_STATUS_OK) {
        if (result.status == NEVA_STATUS_NOT_FOUND) {
            if (lookup->reserved0 == VFSD_BATCH_HIT_SYMLINK) {
                if (hit_symlink_out) *hit_symlink_out = 1U;
            } else if (not_found_world_exec_out) {
                *not_found_world_exec_out = (uint8_t)((lookup->reserved0 & 1U) != 0);
            }
        }
        return result.status;
    }
    if (!result.handle) return NEVA_STATUS_BAD_STATE;
    vfsd_decode_lookup_meta(lookup, meta_out);
    *result_handle = result.handle;
    return NEVA_STATUS_OK;
}

static NevaStatus provider_lookup(uint32_t directory,
                                  const VfsComponent* component,
                                  uint32_t requested_rights,
                                  uint32_t* result_handle) {
    return provider_lookup_ex(directory, component, requested_rights,
                              0U, 0, 0U, 0U, result_handle, NULL, NULL);
}

int vfsd_probe_account_root(void) {
    static const uint8_t name[] = "etc";
    VfsComponent component = { .bytes = name, .length = sizeof(name) - 1U };
    NevaServiceResult opened = sys_service_call(
        g_mounts[2].provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    uint32_t account = 0;
    NevaStatus status = opened.status == NEVA_STATUS_OK && opened.handle
        ? provider_lookup(
              opened.handle, &component,
              HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                  | HANDLE_RIGHT_METADATA_READ,
              &account)
        : NEVA_STATUS_BAD_STATE;
    if (opened.handle) (void)sys_handle_close(opened.handle);
    NevaRemoteObjectInfoV2 remote;
    int valid = status == NEVA_STATUS_OK && account
        && (NevaStatus)(int64_t)sys_rpc(
               account, REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&remote, sizeof(remote)) == NEVA_STATUS_OK
        && remote.object_type == NEVA_OBJECT_TYPE_DIRECTORY
        && remote.interface_id == NEVA_DIRECTORY_INTERFACE_ID;
    if (valid) g_account_root_object_id = remote.object_id;
    if (account) (void)sys_handle_close(account);
    return valid ? 0 : -1;
}

static NevaStatus resolve_synthetic(const VfsMount* mount,
                                    const VfsComponent* components,
                                    uint32_t count,
                                    uint32_t requested_rights,
                                    uint32_t resolve_flags,
                                    uint32_t* reply_handle) {
    if ((requested_rights
         & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS
             | HANDLE_RIGHT_EXECUTE_MAP)) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
        return NEVA_STATUS_NOT_FOUND;
    }
    uint64_t object_id = 0;
    uint32_t methods = 0;
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_QUERY - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_READ_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if (mount->synthetic == 1 && count == 2U && components[1].length == 4U
        && bytes_equal(components[1].bytes, "null", 4U)) {
        object_id = VFSD_SYNTH_DEV_NULL;
        if ((requested_rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
            methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
                | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
        }
    } else if (mount->synthetic == 2 && count == 2U && components[1].length == 4U
               && bytes_equal(components[1].bytes, "self", 4U)) {
        if ((requested_rights & (HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                                 | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK
                                 | HANDLE_RIGHT_METADATA_WRITE)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        object_id = VFSD_SYNTH_PROC_SELF;
    } else if (mount->synthetic == 2 && count == 3U && components[1].length == 4U
               && bytes_equal(components[1].bytes, "self", 4U)
               && components[2].length == 5U
               && bytes_equal(components[2].bytes, "statm", 5U)) {
        if ((requested_rights & (HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                                 | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK
                                 | HANDLE_RIGHT_METADATA_WRITE)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        object_id = VFSD_SYNTH_PROC_STATM;
    } else {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (methods == 0) return NEVA_STATUS_ACCESS_DENIED;
    *reply_handle = vfsd_mint_object(
        NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        object_id, methods);
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}

// 32 sets x 4-way set-associative hash table = 128 cached directory handles,
// staying well below Neva's PROCESS_MAX_HANDLES (512) to leave ample headroom
// for mount roots, providers, epoch SHM, activation, and in-flight IPC handles.
#define VFSD_DIR_CACHE_SETS 32U
#define VFSD_DIR_CACHE_WAYS 4U
#define VFSD_DIR_CACHE_SLOTS (VFSD_DIR_CACHE_SETS * VFSD_DIR_CACHE_WAYS)
#define VFSD_DIR_CACHE_PATH_MAX 256U

typedef struct {
    const VfsMount* mount;
    uint64_t path_hash;
    uint64_t lru_tick;
    uint32_t handle;
    uint32_t dac_epoch;
    uint32_t change_gen;
    uint16_t path_len;
    uint16_t mode;
    uint16_t uid;
    uint16_t gid;
    uint8_t has_dac;
    uint8_t world_exec;
    char path[VFSD_DIR_CACHE_PATH_MAX];
} VfsDirCacheEntry;

static VfsDirCacheEntry g_dir_cache[VFSD_DIR_CACHE_SLOTS];
static uint64_t g_dir_cache_tick;

// Bounded 64 sets x 4-way = 256-entry negative-dentry hash cache.
#define VFSD_NEG_CACHE_SETS 64U
#define VFSD_NEG_CACHE_WAYS 4U
#define VFSD_NEG_CACHE_SLOTS (VFSD_NEG_CACHE_SETS * VFSD_NEG_CACHE_WAYS)
#define VFSD_NEG_CACHE_PATH_MAX 192U

typedef struct {
    const VfsMount* mount;
    uint64_t path_hash;
    uint64_t lru_tick;
    uint32_t ns_epoch;
    uint32_t dac_epoch;
    uint16_t path_len;
    uint16_t caller_euid;
    uint16_t caller_egid;
    uint8_t valid;
    uint8_t world_exec;
    char path[VFSD_NEG_CACHE_PATH_MAX];
} VfsNegCacheEntry;

static VfsNegCacheEntry g_neg_cache[VFSD_NEG_CACHE_SLOTS];
static uint64_t g_neg_cache_tick;

// Tiny 64-entry filter to promote hot parent directories into g_dir_cache on
// batched NevFS paths without adding extra IPCs on one-shot lookups.
#define VFSD_HOT_DIR_SLOTS 64U
typedef struct {
    uint32_t hash32;
    uint8_t hits;
} VfsHotDirSlot;

static VfsHotDirSlot g_hot_dir_filter[VFSD_HOT_DIR_SLOTS];

static int vfsd_hot_dir_should_promote(uint64_t parent_hash) {
    uint32_t h32 = (uint32_t)(parent_hash ^ (parent_hash >> 32));
    uint32_t idx = h32 & (VFSD_HOT_DIR_SLOTS - 1U);
    if (g_hot_dir_filter[idx].hash32 == h32) {
        if (g_hot_dir_filter[idx].hits < 255U) {
            g_hot_dir_filter[idx].hits++;
        }
        return g_hot_dir_filter[idx].hits >= 2U;
    }
    g_hot_dir_filter[idx].hash32 = h32;
    g_hot_dir_filter[idx].hits = 1U;
    return 0;
}

static int vfsd_is_stale_handle_status(NevaStatus status) {
    return status == NEVA_STATUS_STALE
        || status == NEVA_STATUS_PEER_RESTARTED
        || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_BAD_HANDLE;
}

static void vfsd_dir_cache_invalidate_mount(const VfsMount* mount) {
    for (uint32_t i = 0; i < VFSD_DIR_CACHE_SLOTS; i++) {
        if (g_dir_cache[i].mount == mount && g_dir_cache[i].handle != 0U) {
            (void)sys_handle_close(g_dir_cache[i].handle);
            g_dir_cache[i].handle = 0U;
            g_dir_cache[i].mount = NULL;
            g_dir_cache[i].has_dac = 0U;
        }
    }
}

static void vfsd_neg_cache_invalidate_mount(const VfsMount* mount) {
    for (uint32_t i = 0; i < VFSD_NEG_CACHE_SLOTS; i++) {
        if (g_neg_cache[i].valid && g_neg_cache[i].mount == mount) {
            g_neg_cache[i].valid = 0U;
            g_neg_cache[i].mount = NULL;
        }
    }
}

static void vfsd_invalidate_mount_cache(VfsMount* mount) {
    if (!mount) return;
    if (mount->cached_root) {
        (void)sys_handle_close(mount->cached_root);
        mount->cached_root = 0U;
    }
    vfsd_mount_release_epoch(mount);
    mount->root_meta_valid = 0U;
    mount->batch_unsupported = 0U;
    mount->local_ns_epoch++;
    if (mount->local_ns_epoch == 0U) mount->local_ns_epoch = 1U;
    mount->local_dac_epoch++;
    if (mount->local_dac_epoch == 0U) mount->local_dac_epoch = 1U;
    vfsd_dir_cache_invalidate_mount(mount);
    vfsd_neg_cache_invalidate_mount(mount);
}

static void vfsd_mount_sync_epochs(VfsMount* mount, int enforce_posix,
                                   uint32_t client_rights,
                                   uint32_t* ns_epoch_out,
                                   uint32_t* dac_epoch_out) {
    if (mount->epoch_page != NULL) {
        uint32_t cur_ns = __atomic_load_n(
            &mount->epoch_page->ns_epoch, __ATOMIC_ACQUIRE);
        uint32_t cur_dac = __atomic_load_n(
            &mount->epoch_page->dac_epoch, __ATOMIC_ACQUIRE);
        if (cur_dac != mount->last_seen_dac_epoch) {
            vfsd_dir_cache_invalidate_mount(mount);
            mount->root_meta_valid = 0U;
            mount->last_seen_dac_epoch = cur_dac;
        }
        *ns_epoch_out = cur_ns;
        *dac_epoch_out = cur_dac;
        return;
    }
    if (enforce_posix && !mount->read_only
        && (client_rights & (HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE
                             | HANDLE_RIGHT_RENAME_LINK
                             | HANDLE_RIGHT_METADATA_WRITE)) != 0) {
        mount->local_ns_epoch++;
        if (mount->local_ns_epoch == 0U) mount->local_ns_epoch = 1U;
        if ((client_rights & (HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK
                              | HANDLE_RIGHT_METADATA_WRITE)) != 0) {
            mount->local_dac_epoch++;
            if (mount->local_dac_epoch == 0U) mount->local_dac_epoch = 1U;
            vfsd_dir_cache_invalidate_mount(mount);
            mount->root_meta_valid = 0U;
        }
    }
    *ns_epoch_out = mount->local_ns_epoch;
    *dac_epoch_out = mount->local_dac_epoch;
}

static uint32_t vfsd_mount_root_handle(VfsMount* mount, NevaStatus* status_out) {
    if (mount->cached_root) return mount->cached_root;
    NevaServiceResult opened = vfsd_service_call(
        mount->provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (opened.status != NEVA_STATUS_OK) {
        *status_out = opened.status;
        return 0U;
    }
    if (!opened.handle) {
        *status_out = NEVA_STATUS_BAD_STATE;
        return 0U;
    }
    mount->cached_root = opened.handle;
    if (mount == &g_mounts[2] && mount->epoch_page == NULL) {
        vfsd_mount_probe_epoch(mount);
    }
    return mount->cached_root;
}

static int vfsd_is_system_ro_prefix(const VfsComponent* first_comp) {
    if (!first_comp || first_comp->length != 3U) return 0;
    return bytes_equal(first_comp->bytes, "lib", 3U)
        || bytes_equal(first_comp->bytes, "usr", 3U)
        || bytes_equal(first_comp->bytes, "bin", 3U);
}

static int vfsd_posix_access_ok(uint16_t euid, uint16_t egid,
                                uint32_t owner_uid, uint32_t owner_gid,
                                uint32_t mode, uint32_t need_rwx, int is_dir) {
    if (need_rwx == 0U) return 1;
    if (euid == 0U) {
        if (!is_dir && (need_rwx & 1U) != 0 && (mode & 0111U) == 0) {
            return 0;
        }
        return 1;
    }
    uint32_t triad;
    if ((uint32_t)euid == owner_uid) triad = (mode >> 6) & 7U;
    else if ((uint32_t)egid == owner_gid) triad = (mode >> 3) & 7U;
    else triad = mode & 7U;
    return (triad & need_rwx) == need_rwx;
}

static uint32_t vfsd_rights_to_rwx(uint32_t rights, int is_dir) {
    uint32_t rwx = 0U;
    if ((rights & (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_ENUMERATE)) != 0) {
        rwx |= 4U;
    }
    if ((rights & (HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                   | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK)) != 0) {
        rwx |= 2U;
    }
    if ((rights & HANDLE_RIGHT_EXECUTE_MAP) != 0
        || (is_dir && (rights & HANDLE_RIGHT_LOOKUP) != 0)) {
        rwx |= 1U;
    }
    return rwx;
}

static NevaStatus vfsd_check_inline_meta_access(const VfsLookupMeta* meta,
                                                uint16_t euid, uint16_t egid,
                                                uint32_t rights,
                                                int check_dir_exec) {
    int need_meta_write = !check_dir_exec
        && ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0);
    if (meta->kind == NEVA_FS_KIND_DIRECTORY) {
        uint32_t need = check_dir_exec ? 1U : vfsd_rights_to_rwx(rights, 1);
        if ((need == 0U && !need_meta_write) || euid == 0U) {
            return NEVA_STATUS_OK;
        }
        if (need_meta_write && euid != 0U && euid != meta->uid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        return vfsd_posix_access_ok(euid, egid, meta->uid, meta->gid,
                                    meta->mode, need, 1)
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
    }
    if (check_dir_exec) return NEVA_STATUS_NOT_FOUND;
    uint32_t need = vfsd_rights_to_rwx(rights, 0);
    if ((need == 0U && !need_meta_write)
        || (euid == 0U && (need & 1U) == 0U)) {
        return NEVA_STATUS_OK;
    }
    if (need_meta_write && euid != 0U && euid != meta->uid) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return vfsd_posix_access_ok(euid, egid, meta->uid, meta->gid,
                                meta->mode, need, 0)
        ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
}

static NevaStatus vfsd_check_object_access(uint32_t handle, uint16_t euid,
                                           uint16_t egid, uint32_t rights,
                                           int check_dir_exec,
                                           uint32_t* object_type_out) {
    NevaRemoteObjectInfoV2 remote;
    if ((NevaStatus)(int64_t)sys_rpc(
            handle, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (object_type_out) *object_type_out = remote.object_type;
    int need_meta_write = !check_dir_exec
        && ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0);
    if (remote.object_type == NEVA_OBJECT_TYPE_DIRECTORY) {
        uint32_t need = check_dir_exec ? 1U : vfsd_rights_to_rwx(rights, 1);
        if ((need == 0U && !need_meta_write) || euid == 0U) return NEVA_STATUS_OK;
        NevaDirectoryInfoV1 dinfo = { 0 };
        NevaServiceResult q = vfsd_service_call(
            handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dinfo, 0, 0,
            sizeof(dinfo), NEVA_DEADLINE_INFINITE);
        if (q.status != NEVA_STATUS_OK || dinfo.magic != NEVA_DIRECTORY_INFO_MAGIC) {
            return q.status != NEVA_STATUS_OK ? q.status : NEVA_STATUS_BAD_STATE;
        }
        if ((dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER) == 0
            || (dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE) == 0) {
            if (need_meta_write && euid != 0U) return NEVA_STATUS_ACCESS_DENIED;
            return NEVA_STATUS_OK;
        }
        if (need_meta_write && euid != 0U && (uint32_t)euid != dinfo.uid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        return vfsd_posix_access_ok(euid, egid, dinfo.uid, dinfo.gid,
                                    dinfo.mode, need, 1)
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
    }
    if (remote.object_type == NEVA_OBJECT_TYPE_REMOTE_FILE) {
        if (check_dir_exec) return NEVA_STATUS_NOT_FOUND;
        uint32_t need = vfsd_rights_to_rwx(rights, 0);
        if ((need == 0U && !need_meta_write)
            || (euid == 0U && (need & 1U) == 0U)) {
            return NEVA_STATUS_OK;
        }
        NevaRemoteFileInfoV1 finfo = { 0 };
        NevaServiceResult q = vfsd_service_call(
            handle, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&finfo, 0, 0,
            sizeof(finfo), NEVA_DEADLINE_INFINITE);
        if (q.status != NEVA_STATUS_OK || finfo.magic != NEVA_FILE_INFO_MAGIC) {
            return q.status != NEVA_STATUS_OK ? q.status : NEVA_STATUS_BAD_STATE;
        }
        if (need_meta_write && euid != 0U && (uint32_t)euid != finfo.uid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        return vfsd_posix_access_ok(euid, egid, finfo.uid, finfo.gid,
                                    finfo.mode, need, 0)
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
    }
    return NEVA_STATUS_OK;
}

static NevaStatus vfsd_refresh_root_meta(VfsMount* mount, uint32_t dac_epoch) {
    NevaStatus open_status = NEVA_STATUS_OK;
    uint32_t root = vfsd_mount_root_handle(mount, &open_status);
    if (!root) return open_status;
    NevaDirectoryInfoV1 dinfo = { 0 };
    NevaServiceResult q = vfsd_service_call(
        root, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dinfo, 0, 0,
        sizeof(dinfo), NEVA_DEADLINE_INFINITE);
    if (q.status != NEVA_STATUS_OK || dinfo.magic != NEVA_DIRECTORY_INFO_MAGIC) {
        return q.status != NEVA_STATUS_OK ? q.status : NEVA_STATUS_BAD_STATE;
    }
    if ((dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER) != 0
        && (dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE) != 0) {
        mount->root_uid = dinfo.uid;
        mount->root_gid = dinfo.gid;
        mount->root_mode = (uint16_t)(dinfo.mode & 07777U);
        mount->root_dac_epoch = dac_epoch;
        mount->root_meta_valid = 1U;
    }
    return NEVA_STATUS_OK;
}

static int vfsd_dir_cache_find(const VfsMount* mount, const char* path,
                               uint16_t path_len, uint64_t path_hash) {
    uint32_t base = ((uint32_t)(path_hash ^ (path_hash >> 32))
                     & (VFSD_DIR_CACHE_SETS - 1U)) * VFSD_DIR_CACHE_WAYS;
    for (uint32_t w = 0; w < VFSD_DIR_CACHE_WAYS; w++) {
        VfsDirCacheEntry* e = &g_dir_cache[base + w];
        if (e->handle != 0U && e->path_hash == path_hash && e->mount == mount
            && e->path_len == path_len
            && memcmp(e->path, path, path_len) == 0) {
            e->lru_tick = ++g_dir_cache_tick;
            return (int)(base + w);
        }
    }
    return -1;
}

static void vfsd_dir_cache_put(const VfsMount* mount, const char* path,
                               uint16_t path_len, uint64_t path_hash,
                               uint32_t handle, const VfsLookupMeta* meta,
                               uint32_t dac_epoch) {
    uint32_t base = ((uint32_t)(path_hash ^ (path_hash >> 32))
                     & (VFSD_DIR_CACHE_SETS - 1U)) * VFSD_DIR_CACHE_WAYS;
    uint32_t slot = VFSD_DIR_CACHE_SLOTS;
    uint32_t empty_slot = VFSD_DIR_CACHE_SLOTS;
    uint64_t oldest_tick = UINT64_MAX;
    uint32_t lru_slot = base;
    for (uint32_t w = 0; w < VFSD_DIR_CACHE_WAYS; w++) {
        uint32_t idx = base + w;
        VfsDirCacheEntry* e = &g_dir_cache[idx];
        if (e->handle != 0U && e->path_hash == path_hash && e->mount == mount
            && e->path_len == path_len
            && memcmp(e->path, path, path_len) == 0) {
            if (e->handle != handle) (void)sys_handle_close(e->handle);
            slot = idx;
            break;
        } else if (e->handle == 0U) {
            if (empty_slot == VFSD_DIR_CACHE_SLOTS) empty_slot = idx;
        } else if (e->lru_tick < oldest_tick) {
            oldest_tick = e->lru_tick;
            lru_slot = idx;
        }
    }
    if (slot == VFSD_DIR_CACHE_SLOTS) {
        if (empty_slot != VFSD_DIR_CACHE_SLOTS) {
            slot = empty_slot;
        } else {
            slot = lru_slot;
            if (g_dir_cache[slot].handle != 0U) {
                (void)sys_handle_close(g_dir_cache[slot].handle);
            }
        }
    }
    VfsDirCacheEntry* dst = &g_dir_cache[slot];
    dst->mount = mount;
    dst->path_hash = path_hash;
    dst->handle = handle;
    dst->lru_tick = ++g_dir_cache_tick;
    dst->path_len = path_len;
    dst->dac_epoch = dac_epoch;
    if (meta && meta->valid) {
        dst->has_dac = 1U;
        dst->uid = meta->uid;
        dst->gid = meta->gid;
        dst->mode = meta->mode;
        dst->change_gen = meta->change_gen;
        dst->world_exec = (uint8_t)((meta->mode & 0111U) == 0111U);
    } else {
        dst->has_dac = 0U;
        dst->uid = 0U;
        dst->gid = 0U;
        dst->mode = 0U;
        dst->change_gen = 0U;
        dst->world_exec = 0U;
    }
    memcpy(dst->path, path, path_len);
}

static int vfsd_neg_cache_lookup(const VfsMount* mount, const char* path,
                                 uint16_t path_len, uint64_t path_hash,
                                 uint32_t ns_epoch, uint32_t dac_epoch,
                                 uint16_t caller_euid, uint16_t caller_egid) {
    if (path_len == 0U || path_len > VFSD_NEG_CACHE_PATH_MAX) return 0;
    uint32_t base = ((uint32_t)(path_hash ^ (path_hash >> 32))
                     & (VFSD_NEG_CACHE_SETS - 1U)) * VFSD_NEG_CACHE_WAYS;
    for (uint32_t w = 0; w < VFSD_NEG_CACHE_WAYS; w++) {
        VfsNegCacheEntry* e = &g_neg_cache[base + w];
        if (!e->valid || e->path_hash != path_hash || e->mount != mount
            || e->path_len != path_len) {
            continue;
        }
        if (e->ns_epoch != ns_epoch || e->dac_epoch != dac_epoch) {
            continue;
        }
        if (!e->world_exec
            && (e->caller_euid != caller_euid
                || e->caller_egid != caller_egid)) {
            continue;
        }
        if (memcmp(e->path, path, path_len) == 0) {
            e->lru_tick = ++g_neg_cache_tick;
            return 1;
        }
    }
    return 0;
}

static void vfsd_neg_cache_put(const VfsMount* mount, int enforce_posix,
                               const VfsComponent* first_comp,
                               const char* path, uint16_t path_len,
                               uint64_t path_hash,
                               uint32_t snap_ns_epoch, uint32_t snap_dac_epoch,
                               uint16_t caller_euid, uint16_t caller_egid,
                               uint8_t world_exec) {
    if (path_len == 0U || path_len > VFSD_NEG_CACHE_PATH_MAX) return;
    if (enforce_posix) {
        if (mount->epoch_page != NULL) {
            // Linearizability guard: only cache if fsd epochs did not change
            // during the lookup RPC.
            if (__atomic_load_n(&mount->epoch_page->ns_epoch, __ATOMIC_ACQUIRE)
                    != snap_ns_epoch
                || __atomic_load_n(&mount->epoch_page->dac_epoch, __ATOMIC_ACQUIRE)
                    != snap_dac_epoch) {
                return;
            }
        } else {
            // Without fsd shared epoch page, confine negative caching on
            // writable NevFS strictly to immutable system roots (/lib,/usr,/bin).
            if (!vfsd_is_system_ro_prefix(first_comp)) return;
            world_exec = 0U;
        }
    } else {
        world_exec = 1U;
    }

    uint32_t base = ((uint32_t)(path_hash ^ (path_hash >> 32))
                     & (VFSD_NEG_CACHE_SETS - 1U)) * VFSD_NEG_CACHE_WAYS;
    uint32_t slot = VFSD_NEG_CACHE_SLOTS;
    uint32_t empty_slot = VFSD_NEG_CACHE_SLOTS;
    uint64_t oldest_tick = UINT64_MAX;
    uint32_t lru_slot = base;
    for (uint32_t w = 0; w < VFSD_NEG_CACHE_WAYS; w++) {
        uint32_t idx = base + w;
        VfsNegCacheEntry* e = &g_neg_cache[idx];
        if (!e->valid) {
            if (empty_slot == VFSD_NEG_CACHE_SLOTS) empty_slot = idx;
            continue;
        }
        if (e->path_hash == path_hash && e->mount == mount
            && e->path_len == path_len
            && (e->world_exec || world_exec
                || (e->caller_euid == caller_euid
                    && e->caller_egid == caller_egid))
            && memcmp(e->path, path, path_len) == 0) {
            slot = idx;
            break;
        }
        if (e->lru_tick < oldest_tick) {
            oldest_tick = e->lru_tick;
            lru_slot = idx;
        }
    }
    if (slot == VFSD_NEG_CACHE_SLOTS) {
        slot = empty_slot != VFSD_NEG_CACHE_SLOTS ? empty_slot : lru_slot;
    }
    VfsNegCacheEntry* dst = &g_neg_cache[slot];
    dst->mount = mount;
    dst->path_hash = path_hash;
    dst->lru_tick = ++g_neg_cache_tick;
    dst->ns_epoch = snap_ns_epoch;
    dst->dac_epoch = snap_dac_epoch;
    dst->path_len = path_len;
    dst->caller_euid = caller_euid;
    dst->caller_egid = caller_egid;
    dst->valid = 1U;
    dst->world_exec = world_exec;
    memcpy(dst->path, path, path_len);
}

static char g_sym_expand_buf[2][NEVA_FS_EXPANDED_PATH_MAX];
static VfsSymlinkHit g_sym_hit;

static NevaStatus vfsd_read_symlink_handle(uint32_t handle,
                                           uint32_t comp_index,
                                           VfsSymlinkHit* sym_out) {
    if (!sym_out) {
        (void)sys_handle_close(handle);
        return NEVA_STATUS_NOT_FOUND;
    }
    NevaServiceResult rl = vfsd_service_call(
        handle, REMOTE_FILE_RPC_READLINK,
        (uint64_t)(uintptr_t)sym_out->target, 0, 0,
        NEVA_FS_PATH_MAX, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(handle);
    if ((int64_t)rl.status < 0) return rl.status;
    if (rl.value == 0ULL || rl.value > NEVA_FS_PATH_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    sym_out->hit = 1U;
    sym_out->comp_index = comp_index;
    sym_out->target_len = (uint16_t)rl.value;
    return NEVA_STATUS_OK;
}

static NevaStatus vfsd_splice_symlink(
        const VfsComponent in_comp[VFSD_COMPONENT_MAX], uint32_t in_count,
        uint32_t min_keep,
        const VfsSymlinkHit* sym, uint32_t* resolve_flags_inout,
        char out_buf[NEVA_FS_EXPANDED_PATH_MAX],
        VfsComponent out_comp[VFSD_COMPONENT_MAX], uint32_t* out_count_out,
        uint32_t* total_expanded_inout) {
    if (!sym || !sym->hit || sym->comp_index >= in_count
        || sym->target_len == 0U || sym->target_len > NEVA_FS_PATH_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (*total_expanded_inout > NEVA_FS_EXPANDED_PATH_MAX - sym->target_len) {
        return NEVA_STATUS_OVERFLOW;
    }
    *total_expanded_inout += sym->target_len;

    uint32_t rflags = *resolve_flags_inout;
    int is_abs = (sym->target[0] == '/');
    if (is_abs && (rflags & NEVA_RESOLVE_FLAG_BENEATH) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    uint32_t out_count = 0U;
    uint32_t buf_pos = 0U;
    if (!is_abs) {
        for (uint32_t i = 0U; i < sym->comp_index; i++) {
            if (out_count >= VFSD_COMPONENT_MAX
                || buf_pos + in_comp[i].length > NEVA_FS_EXPANDED_PATH_MAX) {
                return NEVA_STATUS_OVERFLOW;
            }
            memcpy(out_buf + buf_pos, in_comp[i].bytes, in_comp[i].length);
            out_comp[out_count++] = (VfsComponent){
                .bytes = (const uint8_t*)(out_buf + buf_pos),
                .length = in_comp[i].length,
            };
            buf_pos += in_comp[i].length;
        }
    }

    uint32_t pop_floor = is_abs ? 0U : min_keep;
    uint16_t cur = 0U;
    while (cur < sym->target_len) {
        while (cur < sym->target_len && sym->target[cur] == '/') cur++;
        if (cur >= sym->target_len) break;
        uint16_t start = cur;
        while (cur < sym->target_len && sym->target[cur] != '/') {
            uint8_t ch = (uint8_t)sym->target[cur];
            if (ch < 0x20U || ch > 0x7EU || ch == '\\') {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            cur++;
        }
        uint16_t len = (uint16_t)(cur - start);
        if (len == 1U && sym->target[start] == '.') continue;
        if (len == 2U && sym->target[start] == '.'
            && sym->target[start + 1U] == '.') {
            if (out_count <= pop_floor) {
                if ((rflags & NEVA_RESOLVE_FLAG_BENEATH) != 0) {
                    return NEVA_STATUS_ACCESS_DENIED;
                }
            } else {
                out_count--;
                buf_pos = (uint32_t)(out_comp[out_count].bytes
                                     - (const uint8_t*)out_buf);
            }
            continue;
        }
        if (len > NEVA_FS_COMPONENT_MAX) return NEVA_STATUS_INVALID_ARGUMENT;
        if (out_count >= VFSD_COMPONENT_MAX
            || buf_pos + len > NEVA_FS_EXPANDED_PATH_MAX) {
            return NEVA_STATUS_OVERFLOW;
        }
        memcpy(out_buf + buf_pos, sym->target + start, len);
        out_comp[out_count++] = (VfsComponent){
            .bytes = (const uint8_t*)(out_buf + buf_pos),
            .length = len,
        };
        buf_pos += len;
    }

    if (sym->comp_index + 1U == in_count
        && sym->target[sym->target_len - 1U] == '/') {
        *resolve_flags_inout |= NEVA_RESOLVE_FLAG_DIRECTORY;
    }

    for (uint32_t i = sym->comp_index + 1U; i < in_count; i++) {
        if (out_count >= VFSD_COMPONENT_MAX
            || buf_pos + in_comp[i].length > NEVA_FS_EXPANDED_PATH_MAX) {
            return NEVA_STATUS_OVERFLOW;
        }
        memcpy(out_buf + buf_pos, in_comp[i].bytes, in_comp[i].length);
        out_comp[out_count++] = (VfsComponent){
            .bytes = (const uint8_t*)(out_buf + buf_pos),
            .length = in_comp[i].length,
        };
        buf_pos += in_comp[i].length;
    }

    *out_count_out = out_count;
    return NEVA_STATUS_OK;
}

static NevaStatus resolve_provider_path(
        VfsMount* mount, const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t first, uint32_t count, uint32_t requested_rights,
        uint32_t resolve_flags, uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* reply_handle, VfsSymlinkHit* sym_out) {
    if (sym_out) sym_out->hit = 0U;
    int is_ext4 = (mount == &g_mounts[1]);
    int enforce_posix = (mount == &g_mounts[2]) || is_ext4;
    int provider_checks_dac = (mount == &g_mounts[2]);
    uint32_t client_rights = requested_rights & ~HANDLE_RIGHT_MOUNT_ADMIN;
    uint32_t snap_ns_epoch = 1U;
    uint32_t snap_dac_epoch = 1U;
    vfsd_mount_sync_epochs(mount, enforce_posix, client_rights,
                           &snap_ns_epoch, &snap_dac_epoch);

    if (first >= count) {
        if (client_rights == 0U) return NEVA_STATUS_ACCESS_DENIED;
        if (enforce_posix && caller_euid != 0U) {
            int need_meta_write = (client_rights & HANDLE_RIGHT_METADATA_WRITE) != 0;
            uint32_t need = vfsd_rights_to_rwx(client_rights, 1);
            if (need != 0U || need_meta_write) {
                if (mount->epoch_page != NULL && mount->root_meta_valid
                    && mount->root_dac_epoch == snap_dac_epoch) {
                    if ((need_meta_write && caller_euid != mount->root_uid)
                        || !vfsd_posix_access_ok(caller_euid, caller_egid,
                                                 mount->root_uid, mount->root_gid,
                                                 mount->root_mode, need, 1)) {
                        return NEVA_STATUS_ACCESS_DENIED;
                    }
                } else {
                    NevaStatus open_status = NEVA_STATUS_OK;
                    uint32_t root = vfsd_mount_root_handle(mount, &open_status);
                    if (!root) return open_status;
                    NevaStatus astatus = vfsd_check_object_access(
                        root, caller_euid, caller_egid, client_rights, 0, NULL);
                    if (astatus != NEVA_STATUS_OK) {
                        if (vfsd_is_stale_handle_status(astatus)) {
                            vfsd_invalidate_mount_cache(mount);
                            root = vfsd_mount_root_handle(mount, &open_status);
                            if (!root) return open_status;
                            astatus = vfsd_check_object_access(
                                root, caller_euid, caller_egid, client_rights, 0, NULL);
                        }
                        if (astatus != NEVA_STATUS_OK) return astatus;
                    }
                }
            }
        }
        NevaServiceResult opened = vfsd_service_call(
            mount->provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
            (uint64_t)client_rights, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (opened.status != NEVA_STATUS_OK) return opened.status;
        if (!opened.handle) return NEVA_STATUS_BAD_STATE;
        *reply_handle = opened.handle;
        return NEVA_STATUS_OK;
    }

    // Build relative path + incremental prefix hashes once for both g_neg_cache
    // and g_dir_cache O(1) lookups.
    char full_path[VFSD_DIR_CACHE_PATH_MAX];
    uint16_t comp_end[VFSD_COMPONENT_MAX];
    uint64_t comp_hash[VFSD_COMPONENT_MAX];
    uint32_t prefix_fit_count = first;
    uint32_t full_len = 0U;
    uint64_t running_hash = 14695981039346656037ULL ^ (uint64_t)(uintptr_t)mount;
    int full_path_fits = 1;
    for (uint32_t k = first; k < count; k++) {
        uint32_t need_sep = (k > first) ? 1U : 0U;
        if (full_len + need_sep + components[k].length > VFSD_DIR_CACHE_PATH_MAX) {
            full_path_fits = 0;
            break;
        }
        if (need_sep) {
            full_path[full_len++] = '/';
            static const uint8_t slash = '/';
            running_hash = vfsd_fnv1a_64_step(running_hash, &slash, 1U);
        }
        memcpy(full_path + full_len, components[k].bytes, components[k].length);
        full_len += components[k].length;
        running_hash = vfsd_fnv1a_64_step(
            running_hash, components[k].bytes, components[k].length);
        comp_end[k] = (uint16_t)full_len;
        comp_hash[k] = running_hash;
        prefix_fit_count = k + 1U;
    }

    // Negative-dentry cache probe (0 IPCs on hit).
    if (full_path_fits && full_len <= VFSD_NEG_CACHE_PATH_MAX
        && vfsd_neg_cache_lookup(mount, full_path, (uint16_t)full_len,
                                 comp_hash[count - 1U],
                                 snap_ns_epoch, snap_dac_epoch,
                                 caller_euid, caller_egid)) {
        return NEVA_STATUS_NOT_FOUND;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt > 0) {
            vfsd_mount_sync_epochs(mount, enforce_posix, client_rights,
                                   &snap_ns_epoch, &snap_dac_epoch);
        }
        uint32_t start_idx = first;
        uint32_t current = 0U;
        int current_cached = 0;
        uint8_t ancestors_world_exec = 1U;

        // O(1) hash-indexed g_dir_cache lookup with local DAC +x validation
        // (active on NevFS batched paths as well as fat32/ext4!).
        // Without fsd's shared epoch page, confine writable NevFS dir caching
        // strictly to immutable system roots (/lib, /usr, /bin).
        int dir_cache_prefix_ok = !enforce_posix
            || mount->epoch_page != NULL
            || vfsd_is_system_ro_prefix(&components[first]);
        int can_use_dir_cache = (count > first + 1U)
            && (prefix_fit_count > first)
            && dir_cache_prefix_ok
            && (!enforce_posix || caller_euid == 0U || mount->epoch_page != NULL);
        if (can_use_dir_cache) {
            int first_slot = vfsd_dir_cache_find(
                mount, full_path, comp_end[first], comp_hash[first]);
            if (first_slot >= 0) {
                int root_dac_ok = 1;
                if (enforce_posix) {
                    if (mount->epoch_page != NULL
                        && (!mount->root_meta_valid
                            || mount->root_dac_epoch != snap_dac_epoch)) {
                        NevaStatus rs = vfsd_refresh_root_meta(
                            mount, snap_dac_epoch);
                        if (rs != NEVA_STATUS_OK) {
                            if (attempt == 0 && vfsd_is_stale_handle_status(rs)) {
                                vfsd_invalidate_mount_cache(mount);
                                continue;
                            }
                            return rs;
                        }
                    }
                    if (mount->root_meta_valid) {
                        if (caller_euid != 0U
                            && !vfsd_posix_access_ok(caller_euid, caller_egid,
                                                     mount->root_uid,
                                                     mount->root_gid,
                                                     mount->root_mode, 1U, 1)) {
                            return NEVA_STATUS_ACCESS_DENIED;
                        }
                        if ((mount->root_mode & 0111U) != 0111U) {
                            ancestors_world_exec = 0U;
                        }
                    } else {
                        ancestors_world_exec = 0U;
                        if (caller_euid != 0U) {
                            // Fail closed: never bypass root +x without verified
                            // root metadata for non-root POSIX callers.
                            root_dac_ok = 0;
                        }
                    }
                }
                if (root_dac_ok) {
                    uint32_t max_k = count - 1U;
                    if (prefix_fit_count < max_k) max_k = prefix_fit_count;
                    for (uint32_t k = first; k < max_k; k++) {
                        int slot = (k == first) ? first_slot
                            : vfsd_dir_cache_find(mount, full_path, comp_end[k],
                                                  comp_hash[k]);
                        if (slot < 0) break;
                        VfsDirCacheEntry* e = &g_dir_cache[slot];
                        if (enforce_posix) {
                            if (!e->has_dac
                                || (mount->epoch_page != NULL
                                    && e->dac_epoch != snap_dac_epoch)) {
                                break;
                            }
                            if (caller_euid != 0U && !e->world_exec
                                && !vfsd_posix_access_ok(caller_euid,
                                                         caller_egid,
                                                         e->uid, e->gid,
                                                         e->mode, 1U, 1)) {
                                return NEVA_STATUS_ACCESS_DENIED;
                            }
                            if (!e->world_exec) ancestors_world_exec = 0U;
                        }
                        start_idx = k + 1U;
                        current = e->handle;
                        current_cached = 1;
                    }
                }
            }
        }
        if (!current) {
            NevaStatus open_status = NEVA_STATUS_OK;
            current = vfsd_mount_root_handle(mount, &open_status);
            if (!current) return open_status;
            current_cached = 1;
            ancestors_world_exec = 1U;
            // For NevFS (provider_checks_dac), fsd checks dir_inode +x
            // atomically at the entry of both batched and single-component
            // DIRECTORY_RPC_LOOKUP. Providers without server-side delegated DAC
            // (ext4) must verify root +x here before walking children.
            if (enforce_posix && !provider_checks_dac) {
                if (!mount->root_meta_valid
                    || mount->root_dac_epoch != snap_dac_epoch) {
                    NevaStatus rs = vfsd_refresh_root_meta(
                        mount, snap_dac_epoch);
                    if (rs != NEVA_STATUS_OK) {
                        if (attempt == 0 && vfsd_is_stale_handle_status(rs)) {
                            vfsd_invalidate_mount_cache(mount);
                            continue;
                        }
                        return rs;
                    }
                }
                if (!mount->root_meta_valid) {
                    if (caller_euid != 0U) return NEVA_STATUS_ACCESS_DENIED;
                    ancestors_world_exec = 0U;
                } else {
                    if (caller_euid != 0U
                        && !vfsd_posix_access_ok(caller_euid, caller_egid,
                                                 mount->root_uid,
                                                 mount->root_gid,
                                                 mount->root_mode, 1U, 1)) {
                        return NEVA_STATUS_ACCESS_DENIED;
                    }
                    if ((mount->root_mode & 0111U) != 0111U) {
                        ancestors_world_exec = 0U;
                    }
                }
            }
        }

        // Populate g_dir_cache on hot multi-component NevFS/batched paths:
        // once a parent directory is accessed >=2 times, promote its missing
        // ancestor chain into g_dir_cache with inline DAC metadata so all
        // subsequent sibling lookups jump straight to the parent handle.
        if (can_use_dir_cache && !mount->batch_unsupported
            && start_idx < count - 1U && prefix_fit_count >= count - 1U
            && (count - 1U - start_idx) <= 4U
            && vfsd_hot_dir_should_promote(comp_hash[count - 2U])) {
            int promote_retry = 0;
            if (enforce_posix && start_idx == first) {
                if (!mount->root_meta_valid
                    || (mount->root_mode & 0111U) != 0111U) {
                    ancestors_world_exec = 0U;
                }
            }
            for (uint32_t k = start_idx; k + 1U < count; k++) {
                uint32_t next = 0U;
                VfsLookupMeta pmeta = { 0 };
                uint8_t step_wexec = 0U;
                NevaStatus pstatus = provider_lookup_ex(
                    current, &components[k], VFSD_NAMESPACE_RIGHTS_MASK, 0U,
                    enforce_posix, caller_euid, caller_egid,
                    &next, &pmeta, &step_wexec);
                if (pstatus != NEVA_STATUS_OK) {
                    if (current_cached && attempt == 0
                        && vfsd_is_stale_handle_status(pstatus)) {
                        vfsd_invalidate_mount_cache(mount);
                        promote_retry = 1;
                        break;
                    }
                    if (pstatus == NEVA_STATUS_NOT_FOUND
                        && (resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) == 0
                        && full_path_fits && full_len <= VFSD_NEG_CACHE_PATH_MAX) {
                        vfsd_neg_cache_put(
                            mount, enforce_posix, &components[first],
                            full_path, (uint16_t)full_len, comp_hash[count - 1U],
                            snap_ns_epoch, snap_dac_epoch,
                            caller_euid, caller_egid,
                            (uint8_t)(ancestors_world_exec && step_wexec));
                    }
                    return pstatus;
                }
                if (pmeta.valid) {
                    if (pmeta.kind == NEVA_FS_KIND_SYMLINK) {
                        *reply_handle = 0U;
                        return vfsd_read_symlink_handle(next, k, sym_out);
                    }
                    if (pmeta.kind != NEVA_FS_KIND_DIRECTORY) {
                        (void)sys_handle_close(next);
                        return NEVA_STATUS_NOT_FOUND;
                    }
                    if (enforce_posix) {
                        NevaStatus astatus = vfsd_check_inline_meta_access(
                            &pmeta, caller_euid, caller_egid,
                            VFSD_NAMESPACE_RIGHTS_MASK, 1);
                        if (astatus != NEVA_STATUS_OK) {
                            (void)sys_handle_close(next);
                            return astatus;
                        }
                        if ((pmeta.mode & 0111U) != 0111U) {
                            ancestors_world_exec = 0U;
                        }
                    }
                    vfsd_dir_cache_put(mount, full_path, comp_end[k],
                                       comp_hash[k], next, &pmeta,
                                       snap_dac_epoch);
                    current = next;
                    current_cached = 1;
                    start_idx = k + 1U;
                } else {
                    // Older fsd without inline metadata reply: skip promotion
                    // and fall through to standard batch lookup cleanly.
                    (void)sys_handle_close(next);
                    break;
                }
            }
            if (promote_retry) continue;
        }

        int retry = 0;
        if (!mount->batch_unsupported && count > start_idx
            && (!enforce_posix || provider_checks_dac
                || count - start_idx == 1U || caller_euid == 0U)) {
            uint32_t batch_handle = 0U;
            VfsLookupMeta meta = { 0 };
            uint8_t neg_world_exec = 0U;
            uint8_t hit_symlink = 0U;
            NevaStatus bstatus = provider_lookup_batch(
                current, components, start_idx, count,
                client_rights, resolve_flags,
                enforce_posix, caller_euid, caller_egid,
                &batch_handle, &meta, &neg_world_exec, &hit_symlink);
            if (bstatus == NEVA_STATUS_OK) {
                if (!current_cached) (void)sys_handle_close(current);
                if (meta.valid && meta.kind == NEVA_FS_KIND_SYMLINK
                    && (resolve_flags & NEVA_RESOLVE_FLAG_NOFOLLOW) == 0
                    && sym_out != NULL) {
                    *reply_handle = 0U;
                    return vfsd_read_symlink_handle(
                        batch_handle, count - 1U, sym_out);
                }
                if (meta.valid) {
                    if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
                        && meta.kind != NEVA_FS_KIND_DIRECTORY) {
                        (void)sys_handle_close(batch_handle);
                        return NEVA_STATUS_NOT_FOUND;
                    }
                    if (enforce_posix) {
                        NevaStatus astatus = vfsd_check_inline_meta_access(
                            &meta, caller_euid, caller_egid, client_rights, 0);
                        if (astatus != NEVA_STATUS_OK) {
                            (void)sys_handle_close(batch_handle);
                            return astatus;
                        }
                    }
                } else {
                    uint32_t obj_type = 0U;
                    int checked_type = 0;
                    if (enforce_posix) {
                        if ((client_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
                            NevaStatus astatus = vfsd_check_object_access(
                                batch_handle, caller_euid, caller_egid,
                                client_rights, 0, &obj_type);
                            if (astatus != NEVA_STATUS_OK) {
                                (void)sys_handle_close(batch_handle);
                                return astatus;
                            }
                            checked_type = 1;
                        } else if (!provider_checks_dac
                                   && (caller_euid != 0U
                                       || (client_rights
                                           & HANDLE_RIGHT_EXECUTE_MAP) != 0)) {
                            (void)sys_handle_close(batch_handle);
                            return NEVA_STATUS_ACCESS_DENIED;
                        }
                    }
                    if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
                        if (checked_type) {
                            if (obj_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                                (void)sys_handle_close(batch_handle);
                                return NEVA_STATUS_NOT_FOUND;
                            }
                        } else {
                            NevaRemoteObjectInfoV2 remote;
                            if ((NevaStatus)(int64_t)sys_rpc(
                                    batch_handle, REMOTE_OBJECT_RPC_QUERY,
                                    (uint64_t)(uintptr_t)&remote, sizeof(remote))
                                    != NEVA_STATUS_OK
                                || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                                (void)sys_handle_close(batch_handle);
                                return NEVA_STATUS_NOT_FOUND;
                            }
                        }
                    }
                }
                *reply_handle = batch_handle;
                return NEVA_STATUS_OK;
            }
            if (bstatus == NEVA_STATUS_NOT_SUPPORTED) {
                mount->batch_unsupported = 1;
            } else if (bstatus == NEVA_STATUS_NOT_FOUND && hit_symlink) {
                // Intermediate symlink encountered during batch lookup: fall
                // through cleanly to component-by-component walk without
                // negative caching.
            } else {
                if (!current_cached) (void)sys_handle_close(current);
                if (current_cached && attempt == 0
                    && vfsd_is_stale_handle_status(bstatus)) {
                    vfsd_invalidate_mount_cache(mount);
                    continue;
                }
                if (bstatus == NEVA_STATUS_NOT_FOUND
                    && (resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) == 0
                    && full_path_fits && full_len <= VFSD_NEG_CACHE_PATH_MAX) {
                    vfsd_neg_cache_put(
                        mount, enforce_posix, &components[first],
                        full_path, (uint16_t)full_len, comp_hash[count - 1U],
                        snap_ns_epoch, snap_dac_epoch,
                        caller_euid, caller_egid,
                        (uint8_t)(ancestors_world_exec && neg_world_exec));
                }
                return bstatus;
            }
        }
        for (uint32_t i = start_idx; i < count; i++) {
            uint32_t next = 0U;
            VfsLookupMeta meta = { 0 };
            uint8_t step_wexec = 0U;
            int is_final = (i + 1U == count);
            uint32_t rights = !is_final
                ? VFSD_NAMESPACE_RIGHTS_MASK
                : client_rights;
            NevaStatus status = provider_lookup_ex(
                current, &components[i], rights,
                is_final ? resolve_flags : 0U,
                enforce_posix, caller_euid, caller_egid,
                &next, &meta, &step_wexec);
            if (!current_cached) (void)sys_handle_close(current);
            if (status != NEVA_STATUS_OK) {
                if (current_cached && attempt == 0
                    && vfsd_is_stale_handle_status(status)) {
                    vfsd_invalidate_mount_cache(mount);
                    retry = 1;
                    break;
                }
                if (status == NEVA_STATUS_NOT_FOUND
                    && (resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) == 0
                    && full_path_fits && full_len <= VFSD_NEG_CACHE_PATH_MAX) {
                    vfsd_neg_cache_put(
                        mount, enforce_posix, &components[first],
                        full_path, (uint16_t)full_len, comp_hash[count - 1U],
                        snap_ns_epoch, snap_dac_epoch,
                        caller_euid, caller_egid,
                        (uint8_t)(ancestors_world_exec && step_wexec));
                }
                return status;
            }
            current = next;
            current_cached = 0;
            if (!is_final) {
                NevaStatus astatus = NEVA_STATUS_OK;
                if (meta.valid) {
                    if (meta.kind == NEVA_FS_KIND_SYMLINK) {
                        *reply_handle = 0U;
                        return vfsd_read_symlink_handle(current, i, sym_out);
                    }
                    if (meta.kind != NEVA_FS_KIND_DIRECTORY) {
                        astatus = NEVA_STATUS_NOT_FOUND;
                    } else if (enforce_posix) {
                        astatus = vfsd_check_inline_meta_access(
                            &meta, caller_euid, caller_egid, rights, 1);
                        if ((meta.mode & 0111U) != 0111U) {
                            ancestors_world_exec = 0U;
                        }
                    }
                } else {
                    uint32_t obj_type = 0U;
                    astatus = enforce_posix
                        ? vfsd_check_object_access(
                              current, caller_euid, caller_egid, rights, 1,
                              &obj_type)
                        : NEVA_STATUS_OK;
                    if (!enforce_posix) {
                        NevaRemoteObjectInfoV2 remote;
                        if ((NevaStatus)(int64_t)sys_rpc(
                                current, REMOTE_OBJECT_RPC_QUERY,
                                (uint64_t)(uintptr_t)&remote, sizeof(remote))
                                != NEVA_STATUS_OK
                            || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                            astatus = NEVA_STATUS_NOT_FOUND;
                        }
                    } else if (astatus == NEVA_STATUS_OK
                               && obj_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                        astatus = NEVA_STATUS_NOT_FOUND;
                    }
                }
                if (astatus != NEVA_STATUS_OK) {
                    (void)sys_handle_close(current);
                    return astatus;
                }
                if (i < prefix_fit_count && dir_cache_prefix_ok
                    && (!enforce_posix || meta.valid || caller_euid == 0U)) {
                    vfsd_dir_cache_put(mount, full_path, comp_end[i],
                                       comp_hash[i], current, &meta,
                                       snap_dac_epoch);
                    current_cached = 1;
                }
            } else {
                if (meta.valid && meta.kind == NEVA_FS_KIND_SYMLINK
                    && (resolve_flags & NEVA_RESOLVE_FLAG_NOFOLLOW) == 0
                    && sym_out != NULL) {
                    *reply_handle = 0U;
                    return vfsd_read_symlink_handle(current, i, sym_out);
                }
                if (meta.valid) {
                    if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
                        && meta.kind != NEVA_FS_KIND_DIRECTORY) {
                        (void)sys_handle_close(current);
                        return NEVA_STATUS_NOT_FOUND;
                    }
                    if (enforce_posix) {
                        NevaStatus astatus = vfsd_check_inline_meta_access(
                            &meta, caller_euid, caller_egid, client_rights, 0);
                        if (astatus != NEVA_STATUS_OK) {
                            (void)sys_handle_close(current);
                            return astatus;
                        }
                    }
                } else {
                    uint32_t obj_type = 0U;
                    int checked_type = 0;
                    if (enforce_posix) {
                        if ((client_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
                            NevaStatus astatus = vfsd_check_object_access(
                                current, caller_euid, caller_egid, client_rights,
                                0, &obj_type);
                            if (astatus != NEVA_STATUS_OK) {
                                (void)sys_handle_close(current);
                                return astatus;
                            }
                            checked_type = 1;
                        } else if (!provider_checks_dac
                                   && (caller_euid != 0U
                                       || (client_rights
                                           & HANDLE_RIGHT_EXECUTE_MAP) != 0)) {
                            (void)sys_handle_close(current);
                            return NEVA_STATUS_ACCESS_DENIED;
                        }
                    }
                    if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
                        if (checked_type) {
                            if (obj_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                                (void)sys_handle_close(current);
                                return NEVA_STATUS_NOT_FOUND;
                            }
                        } else {
                            NevaRemoteObjectInfoV2 remote;
                            if ((NevaStatus)(int64_t)sys_rpc(
                                    current, REMOTE_OBJECT_RPC_QUERY,
                                    (uint64_t)(uintptr_t)&remote, sizeof(remote))
                                    != NEVA_STATUS_OK
                                || remote.object_type
                                       != NEVA_OBJECT_TYPE_DIRECTORY) {
                                (void)sys_handle_close(current);
                                return NEVA_STATUS_NOT_FOUND;
                            }
                        }
                    }
                }
            }
        }
        if (retry) continue;

        *reply_handle = current;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_STALE;
}

NevaStatus vfsd_resolve_path(const NevaFsResolveV1* request,
                             uint32_t payload_length,
                             uint16_t caller_euid, uint16_t caller_egid,
                             uint32_t* reply_handle) {
    VfsComponent comp_buf[2][VFSD_COMPONENT_MAX];
    uint32_t cur_buf = 0U;
    uint32_t count = 0U;
    if (vfsd_split_path(request, payload_length, comp_buf[0], &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t rflags = request->resolve_flags;
    uint32_t total_expanded = 0U;
    VfsMount* initial_mount = NULL;

    for (uint32_t depth = 0U; ; depth++) {
        VfsComponent* components = comp_buf[cur_buf];
        if (count == 0U) return NEVA_STATUS_NOT_FOUND;
        VfsMount* mount = find_mount(&components[0]);
        if (!mount) return NEVA_STATUS_NOT_FOUND;
        if (depth == 0U) {
            initial_mount = mount;
        } else if ((rflags & NEVA_RESOLVE_FLAG_NO_XDEV) != 0
                   && mount != initial_mount) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (mount->synthetic) {
            return resolve_synthetic(mount, components, count,
                                     request->requested_rights,
                                     rflags, reply_handle);
        }
        g_sym_hit.hit = 0U;
        NevaStatus status = resolve_provider_path(
            mount, components, 1U, count, request->requested_rights,
            rflags, caller_euid, caller_egid, reply_handle, &g_sym_hit);
        if (status != NEVA_STATUS_OK || !g_sym_hit.hit) return status;
        if (depth >= NEVA_FS_SYMLINK_DEPTH_MAX) return NEVA_STATUS_OVERFLOW;

        uint32_t next_buf = cur_buf ^ 1U;
        uint32_t next_count = 0U;
        status = vfsd_splice_symlink(
            components, count, 1U, &g_sym_hit, &rflags,
            g_sym_expand_buf[next_buf], comp_buf[next_buf],
            &next_count, &total_expanded);
        if (status != NEVA_STATUS_OK) return status;
        // In legacy mount-prefixed namespaces (/nevfs/..., /ext4/...), an
        // absolute symlink target inside a filesystem (e.g. "/bin/sh") does
        // not name a top-level mount; keep it rooted inside the same mount.
        if (g_sym_hit.target[0] == '/'
            && (next_count == 0U || !find_mount(&comp_buf[next_buf][0]))) {
            if (next_count >= VFSD_COMPONENT_MAX) return NEVA_STATUS_OVERFLOW;
            for (uint32_t k = next_count; k > 0U; k--) {
                comp_buf[next_buf][k] = comp_buf[next_buf][k - 1U];
            }
            comp_buf[next_buf][0] = (VfsComponent){
                .bytes = (const uint8_t*)mount->name,
                .length = mount->name_length,
            };
            next_count++;
        }
        cur_buf = next_buf;
        count = next_count;
    }
}

static int vfsd_system_ro_path_forbidden(
        const VfsComponent components[VFSD_COMPONENT_MAX], uint32_t count) {
    if (count == 0) return 0;
    if (components[0].length == 4U
        && bytes_equal(components[0].bytes, "root", 4U)) {
        return 1;
    }
    if (count >= 2U && components[0].length == 3U
        && bytes_equal(components[0].bytes, "etc", 3U)
        && components[1].length == 6U
        && bytes_equal(components[1].bytes, "shadow", 6U)) {
        return 1;
    }
    return 0;
}

static NevaStatus resolve_system_ro_once(
        const VfsComponent components[VFSD_COMPONENT_MAX], uint32_t count,
        uint32_t requested_rights, uint32_t resolve_flags,
        uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* reply_handle, VfsSymlinkHit* sym_out) {
    if ((requested_rights & ~VFSD_SYSTEM_RO_REQUEST_RIGHTS) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (vfsd_system_ro_path_forbidden(components, count)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return resolve_provider_path(
        &g_mounts[2], components, 0U, count, requested_rights,
        resolve_flags, caller_euid, caller_egid, reply_handle, sym_out);
}

NevaStatus vfsd_resolve_system_ro(const NevaFsResolveV1* request,
                                  uint32_t payload_length,
                                  uint16_t caller_euid, uint16_t caller_egid,
                                  uint32_t* reply_handle) {
    VfsComponent comp_buf[2][VFSD_COMPONENT_MAX];
    uint32_t cur_buf = 0U;
    uint32_t count = 0U;
    if (vfsd_split_path(request, payload_length, comp_buf[0], &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t rflags = request->resolve_flags;
    uint32_t total_expanded = 0U;
    for (uint32_t depth = 0U; ; depth++) {
        g_sym_hit.hit = 0U;
        NevaStatus status = resolve_system_ro_once(
            comp_buf[cur_buf], count, request->requested_rights, rflags,
            caller_euid, caller_egid, reply_handle, &g_sym_hit);
        if (status != NEVA_STATUS_OK || !g_sym_hit.hit) return status;
        if (depth >= NEVA_FS_SYMLINK_DEPTH_MAX) return NEVA_STATUS_OVERFLOW;
        uint32_t next_buf = cur_buf ^ 1U;
        uint32_t next_count = 0U;
        status = vfsd_splice_symlink(
            comp_buf[cur_buf], count, 0U, &g_sym_hit, &rflags,
            g_sym_expand_buf[next_buf], comp_buf[next_buf],
            &next_count, &total_expanded);
        if (status != NEVA_STATUS_OK) return status;
        cur_buf = next_buf;
        count = next_count;
    }
}

NevaStatus vfsd_resolve_account_ro(const NevaFsResolveV1* request,
                                   uint32_t payload_length,
                                   uint16_t caller_euid, uint16_t caller_egid,
                                   uint32_t* reply_handle) {
    VfsComponent comp_buf[2][VFSD_COMPONENT_MAX];
    uint32_t cur_buf = 0U;
    uint32_t count = 0U;
    if (vfsd_split_path(request, payload_length, comp_buf[0], &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((request->requested_rights & ~VFSD_ACCOUNT_RO_REQUEST_RIGHTS) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    uint32_t rflags = request->resolve_flags;
    uint32_t total_expanded = 0U;
    for (uint32_t depth = 0U; ; depth++) {
        VfsComponent* components = comp_buf[cur_buf];
        if (count == 0U || components[0].length != 3U
            || !bytes_equal(components[0].bytes, "etc", 3U)) {
            return NEVA_STATUS_NOT_FOUND;
        }
        g_sym_hit.hit = 0U;
        NevaStatus status = resolve_provider_path(
            &g_mounts[2], components, 0U, count, request->requested_rights,
            rflags, caller_euid, caller_egid, reply_handle, &g_sym_hit);
        if (status != NEVA_STATUS_OK || !g_sym_hit.hit) return status;
        if (depth >= NEVA_FS_SYMLINK_DEPTH_MAX) return NEVA_STATUS_OVERFLOW;
        uint32_t next_buf = cur_buf ^ 1U;
        uint32_t next_count = 0U;
        status = vfsd_splice_symlink(
            components, count, 0U, &g_sym_hit, &rflags,
            g_sym_expand_buf[next_buf], comp_buf[next_buf],
            &next_count, &total_expanded);
        if (status != NEVA_STATUS_OK) return status;
        cur_buf = next_buf;
        count = next_count;
    }
}

static NevaStatus resolve_private_tmp(
        uint16_t unit, const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t count, uint32_t requested_rights, uint32_t resolve_flags,
        uint32_t* reply_handle, VfsSymlinkHit* sym_out) {
    if ((requested_rights
         & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return vfsd_private_tmp_resolve_path(
        unit, components, 1U, count, requested_rights, resolve_flags,
        reply_handle, sym_out);
}

NevaStatus vfsd_resolve_unit_namespace(
        uint16_t unit, const NevaFsResolveV1* request,
        uint32_t payload_length, uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* reply_handle) {
    if (unit >= g_manifest.unit_count
        || g_manifest.units[unit].kind != INIT_UNIT_SERVICE) {
        return NEVA_STATUS_STALE;
    }
    VfsComponent comp_buf[2][VFSD_COMPONENT_MAX];
    uint32_t cur_buf = 0U;
    uint32_t count = 0U;
    if (vfsd_split_path(request, payload_length, comp_buf[0], &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t rflags = request->resolve_flags;
    uint32_t total_expanded = 0U;
    int initial_is_tmp = 0;

    for (uint32_t depth = 0U; ; depth++) {
        VfsComponent* components = comp_buf[cur_buf];
        g_sym_hit.hit = 0U;
        int is_tmp = (count > 0U && g_manifest.units[unit].private_tmp
                      && components[0].length == 3U
                      && bytes_equal(components[0].bytes, "tmp", 3U));
        if (depth == 0U) {
            initial_is_tmp = is_tmp;
        } else if ((rflags & NEVA_RESOLVE_FLAG_NO_XDEV) != 0
                   && is_tmp != initial_is_tmp) {
            return NEVA_STATUS_ACCESS_DENIED;
        }

        NevaStatus status;
        if (count == 0U) {
            if (g_manifest.units[unit].root_mode == INIT_ROOT_SYSTEM_RO) {
                status = resolve_system_ro_once(
                    components, 0U, request->requested_rights, rflags,
                    caller_euid, caller_egid, reply_handle, &g_sym_hit);
            } else {
                return NEVA_STATUS_NOT_FOUND;
            }
        } else if (is_tmp) {
            status = resolve_private_tmp(
                unit, components, count, request->requested_rights, rflags,
                reply_handle, &g_sym_hit);
        } else {
            const VfsIndexedRule* matched = matching_rule(
                unit, components, count);
            if (!matched) {
                status = g_manifest.units[unit].root_mode == INIT_ROOT_SYSTEM_RO
                    ? resolve_system_ro_once(
                          components, count, request->requested_rights, rflags,
                          caller_euid, caller_egid, reply_handle, &g_sym_hit)
                    : NEVA_STATUS_NOT_FOUND;
            } else {
                const InitFsRule* rule = matched->rule;
                if ((request->requested_rights
                     & ~(rule->rights | VFSD_REQUEST_META_RIGHTS)) != 0) {
                    return NEVA_STATUS_ACCESS_DENIED;
                }
                if (matched->is_identity) {
                    status = resolve_provider_path(
                        &g_mounts[2], components, 0U, count,
                        request->requested_rights, rflags,
                        caller_euid, caller_egid, reply_handle, &g_sym_hit);
                } else {
                    if (!matched->source_valid
                        || (uint32_t)matched->source_count + count
                               - (uint32_t)matched->target_count
                               > VFSD_COMPONENT_MAX) {
                        return NEVA_STATUS_BAD_STATE;
                    }
                    VfsComponent provider_components[VFSD_COMPONENT_MAX];
                    uint32_t source_count = matched->source_count;
                    for (uint32_t p = 0U; p < source_count; p++) {
                        provider_components[p] = matched->source[p];
                    }
                    for (uint32_t part = matched->target_count;
                         part < count; part++) {
                        provider_components[source_count++] = components[part];
                    }
                    if (source_count == 0U) return NEVA_STATUS_NOT_FOUND;
                    status = resolve_provider_path(
                        &g_mounts[2], provider_components, 0U, source_count,
                        request->requested_rights, rflags,
                        caller_euid, caller_egid, reply_handle, &g_sym_hit);
                    if (status == NEVA_STATUS_OK && g_sym_hit.hit) {
                        if (g_sym_hit.comp_index < matched->source_count) {
                            return NEVA_STATUS_ACCESS_DENIED;
                        }
                        g_sym_hit.comp_index = g_sym_hit.comp_index
                            - matched->source_count + matched->target_count;
                    }
                }
            }
        }
        if (status != NEVA_STATUS_OK || !g_sym_hit.hit) return status;
        if (depth >= NEVA_FS_SYMLINK_DEPTH_MAX) return NEVA_STATUS_OVERFLOW;

        uint32_t next_buf = cur_buf ^ 1U;
        uint32_t next_count = 0U;
        status = vfsd_splice_symlink(
            components, count, 0U, &g_sym_hit, &rflags,
            g_sym_expand_buf[next_buf], comp_buf[next_buf],
            &next_count, &total_expanded);
        if (status != NEVA_STATUS_OK) return status;
        cur_buf = next_buf;
        count = next_count;
    }
}
