#include "vfsd_internal.h"

static NevaServiceResult vfsd_service_call(
        uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
        uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    for (uint32_t attempt = 0; attempt < 128U; attempt++) {
        NevaServiceResult res = sys_service_call(
            remote, method, arg0, arg1, transfer_handle,
            payload_length, deadline);
        if (res.status != NEVA_STATUS_LIMIT_REACHED) return res;
        if (attempt < 16U) sys_yield();
        else sys_sleep(1);
    }
    return sys_service_call(
        remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline);
}

int vfsd_provider_probe(VfsMount* mount) {
    NevaRemoteObjectInfoV2 remote;
    NevaMountProviderInfoV1 info;
    NevaMountHealthV1 health;
    if ((NevaStatus)(int64_t)sys_rpc(
            mount->provider, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_MOUNT_PROVIDER_INTERFACE_ID
        || sys_service_call(
               mount->provider, MOUNT_PROVIDER_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || info.magic != NEVA_MOUNT_PROVIDER_MAGIC
        || sys_service_call(
               mount->provider, MOUNT_PROVIDER_RPC_HEALTH,
               (uint64_t)(uintptr_t)&health, 0, 0, sizeof(health),
               NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || health.state != NEVA_MOUNT_HEALTH_READY) {
        return -1;
    }
    mount->provider_id = remote.object_id;
    mount->root_object_id = info.root_object_id;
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
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count;
    uint8_t valid;
} VfsParsedRule;

static VfsParsedRule g_parsed_rules[INITD_MAX_FS_RULES];

void vfsd_init_rule_index(void) {
    memset(g_parsed_rules, 0, sizeof(g_parsed_rules));
    uint16_t limit = g_manifest.fs_rule_count;
    if (limit > INITD_MAX_FS_RULES) limit = INITD_MAX_FS_RULES;
    for (uint16_t i = 0; i < limit; i++) {
        uint32_t count = 0;
        if (split_manifest_path(g_manifest.fs_rules[i].target,
                                g_parsed_rules[i].components, &count) == 0
            && count > 0) {
            g_parsed_rules[i].count = count;
            g_parsed_rules[i].valid = 1;
        }
    }
}

static const InitFsRule* matching_rule(
        uint16_t unit, const VfsComponent path[VFSD_COMPONENT_MAX],
        uint32_t count, uint32_t* target_count) {
    const InitFsRule* best = NULL;
    *target_count = 0;
    uint16_t limit = g_manifest.fs_rule_count;
    if (limit > INITD_MAX_FS_RULES) limit = INITD_MAX_FS_RULES;
    for (uint16_t index = 0; index < limit; index++) {
        const InitFsRule* rule = &g_manifest.fs_rules[index];
        if (rule->unit != unit || !g_parsed_rules[index].valid) continue;
        uint32_t candidate_count = g_parsed_rules[index].count;
        if (candidate_count > count || candidate_count <= *target_count) {
            continue;
        }
        int matches = 1;
        for (uint32_t part = 0; part < candidate_count; part++) {
            if (!component_equal(&path[part],
                                 &g_parsed_rules[index].components[part])) {
                matches = 0;
                break;
            }
        }
        if (matches) {
            best = rule;
            *target_count = candidate_count;
        }
    }
    return best;
}


static VfsMount* find_mount(const VfsComponent* component) {
    for (uint32_t i = 0; i < VFSD_MOUNT_MAX; i++) {
        if (component->length == g_mounts[i].name_length
            && bytes_equal(component->bytes, g_mounts[i].name,
                           component->length)) return &g_mounts[i];
    }
    return NULL;
}

static NevaStatus provider_lookup_ex(uint32_t directory,
                                     const VfsComponent* component,
                                     uint32_t requested_rights,
                                     uint32_t resolve_flags,
                                     int delegate_cred,
                                     uint16_t caller_euid,
                                     uint16_t caller_egid,
                                     uint32_t* result_handle) {
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_COMPONENT_MAX] = { 0 };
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
    if (result.status != NEVA_STATUS_OK) return result.status;
    if (!result.handle) return NEVA_STATUS_BAD_STATE;
    *result_handle = result.handle;
    return NEVA_STATUS_OK;
}

static NevaStatus provider_lookup_batch(
        uint32_t directory,
        const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t start_idx, uint32_t count,
        uint32_t requested_rights, uint32_t resolve_flags,
        uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* result_handle) {
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX] = { 0 };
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
    lookup->reserved[0] = (VFSD_DELEGATED_CRED_MAGIC << 32)
        | ((uint64_t)caller_euid << 16)
        | (uint64_t)caller_egid;
    lookup->reserved[1] = VFSD_BATCH_LOOKUP_MAGIC;
    NevaServiceResult result = vfsd_service_call(
        directory, DIRECTORY_RPC_LOOKUP, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*lookup) + pos, NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK) return result.status;
    if (!result.handle) return NEVA_STATUS_BAD_STATE;
    *result_handle = result.handle;
    return NEVA_STATUS_OK;
}

static NevaStatus provider_lookup(uint32_t directory,
                                  const VfsComponent* component,
                                  uint32_t requested_rights,
                                  uint32_t* result_handle) {
    return provider_lookup_ex(directory, component, requested_rights,
                              0U, 0, 0U, 0U, result_handle);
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
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_READ_AT - 1U);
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

// Keep below Neva's PROCESS_MAX_HANDLES (128) so cached dir handles leave room
// for mount roots, providers, service ports, and in-flight IPC handles.
#define VFSD_DIR_CACHE_MAX 64U
#define VFSD_DIR_CACHE_PATH_MAX 128U

typedef struct {
    const VfsMount* mount;
    uint32_t handle;
    uint64_t lru_tick;
    uint16_t path_len;
    char path[VFSD_DIR_CACHE_PATH_MAX];
} VfsDirCacheEntry;

static VfsDirCacheEntry g_dir_cache[VFSD_DIR_CACHE_MAX];
static uint64_t g_dir_cache_tick;

static int vfsd_is_stale_handle_status(NevaStatus status) {
    return status == NEVA_STATUS_STALE
        || status == NEVA_STATUS_PEER_RESTARTED
        || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_BAD_HANDLE;
}

static void vfsd_invalidate_mount_cache(VfsMount* mount) {
    if (!mount) return;
    if (mount->cached_root) {
        (void)sys_handle_close(mount->cached_root);
        mount->cached_root = 0U;
    }
    for (uint32_t i = 0; i < VFSD_DIR_CACHE_MAX; i++) {
        if (g_dir_cache[i].mount == mount) {
            if (g_dir_cache[i].handle) {
                (void)sys_handle_close(g_dir_cache[i].handle);
            }
            g_dir_cache[i] = (VfsDirCacheEntry){ 0 };
        }
    }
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
    return mount->cached_root;
}

static int vfsd_is_cacheable_system_root(const VfsComponent* first_comp) {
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
        if (need == 0U && !need_meta_write) return NEVA_STATUS_OK;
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

static int vfsd_format_prefix(const VfsComponent components[VFSD_COMPONENT_MAX],
                              uint32_t first, uint32_t end_inclusive,
                              char out_buf[VFSD_DIR_CACHE_PATH_MAX],
                              uint16_t* len_out) {
    uint32_t pos = 0U;
    for (uint32_t i = first; i <= end_inclusive; i++) {
        if (i > first) {
            if (pos + 1U >= VFSD_DIR_CACHE_PATH_MAX) return -1;
            out_buf[pos++] = '/';
        }
        if (pos + components[i].length >= VFSD_DIR_CACHE_PATH_MAX) return -1;
        memcpy(out_buf + pos, components[i].bytes, components[i].length);
        pos += components[i].length;
    }
    out_buf[pos] = '\0';
    *len_out = (uint16_t)pos;
    return 0;
}

static int vfsd_dir_cache_find(const VfsMount* mount, const char* path,
                               uint16_t path_len) {
    for (uint32_t i = 0; i < VFSD_DIR_CACHE_MAX; i++) {
        VfsDirCacheEntry* e = &g_dir_cache[i];
        if (e->mount == mount && e->handle != 0U && e->path_len == path_len
            && memcmp(e->path, path, path_len) == 0) {
            e->lru_tick = ++g_dir_cache_tick;
            return (int)i;
        }
    }
    return -1;
}

static void vfsd_dir_cache_put(const VfsMount* mount, const char* path,
                               uint16_t path_len, uint32_t handle) {
    uint32_t slot = VFSD_DIR_CACHE_MAX;
    uint32_t empty_slot = VFSD_DIR_CACHE_MAX;
    uint64_t oldest_tick = UINT64_MAX;
    uint32_t lru_slot = 0U;
    for (uint32_t i = 0; i < VFSD_DIR_CACHE_MAX; i++) {
        VfsDirCacheEntry* e = &g_dir_cache[i];
        if (e->mount == mount && e->handle != 0U && e->path_len == path_len
            && memcmp(e->path, path, path_len) == 0) {
            if (e->handle != handle) (void)sys_handle_close(e->handle);
            slot = i;
            break;
        } else if (e->handle == 0U) {
            if (empty_slot == VFSD_DIR_CACHE_MAX) {
                empty_slot = i;
            }
        } else if (e->lru_tick < oldest_tick) {
            oldest_tick = e->lru_tick;
            lru_slot = i;
        }
    }
    if (slot == VFSD_DIR_CACHE_MAX) {
        if (empty_slot != VFSD_DIR_CACHE_MAX) {
            slot = empty_slot;
        } else {
            slot = lru_slot;
            if (g_dir_cache[slot].handle) {
                (void)sys_handle_close(g_dir_cache[slot].handle);
            }
        }
    }
    VfsDirCacheEntry* dst = &g_dir_cache[slot];
    dst->mount = mount;
    dst->handle = handle;
    dst->lru_tick = ++g_dir_cache_tick;
    dst->path_len = path_len;
    memcpy(dst->path, path, path_len);
}

static NevaStatus resolve_provider_path(
        VfsMount* mount, const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t first, uint32_t count, uint32_t requested_rights,
        uint32_t resolve_flags, uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* reply_handle) {
    int enforce_posix = (mount == &g_mounts[2]);
    uint32_t client_rights = requested_rights & ~HANDLE_RIGHT_MOUNT_ADMIN;
    if (first >= count) {
        if (client_rights == 0U) return NEVA_STATUS_ACCESS_DENIED;
        if (enforce_posix) {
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
        NevaServiceResult opened = vfsd_service_call(
            mount->provider, MOUNT_PROVIDER_RPC_OPEN_ROOT,
            (uint64_t)client_rights, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (opened.status != NEVA_STATUS_OK) return opened.status;
        if (!opened.handle) return NEVA_STATUS_BAD_STATE;
        *reply_handle = opened.handle;
        return NEVA_STATUS_OK;
    }

    int cacheable_root = vfsd_is_cacheable_system_root(&components[first]);
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t start_idx = first;
        uint32_t current = 0U;
        int current_cached = 0;
        int cache_stale = 0;

        if (cacheable_root && count > first + 1U) {
            if (!enforce_posix || caller_euid == 0U) {
                for (uint32_t k = count - 1U; k > first;) {
                    k--;
                    char prefix[VFSD_DIR_CACHE_PATH_MAX];
                    uint16_t prefix_len = 0U;
                    if (vfsd_format_prefix(components, first, k,
                                           prefix, &prefix_len) == 0) {
                        int slot = vfsd_dir_cache_find(mount, prefix, prefix_len);
                        if (slot >= 0) {
                            start_idx = k + 1U;
                            current = g_dir_cache[slot].handle;
                            current_cached = 1;
                            break;
                        }
                    }
                }
            } else {
                // Non-root POSIX callers must pass live +x traversal checks on
                // every cached ancestor directory so chmod/chown cannot be bypassed.
                for (uint32_t k = first; k + 1U < count; k++) {
                    char prefix[VFSD_DIR_CACHE_PATH_MAX];
                    uint16_t prefix_len = 0U;
                    if (vfsd_format_prefix(components, first, k,
                                           prefix, &prefix_len) != 0) {
                        break;
                    }
                    int slot = vfsd_dir_cache_find(mount, prefix, prefix_len);
                    if (slot < 0) break;
                    NevaStatus astatus = vfsd_check_object_access(
                        g_dir_cache[slot].handle, caller_euid, caller_egid,
                        HANDLE_RIGHT_LOOKUP, 1, NULL);
                    if (astatus != NEVA_STATUS_OK) {
                        if (attempt == 0 && vfsd_is_stale_handle_status(astatus)) {
                            vfsd_invalidate_mount_cache(mount);
                            cache_stale = 1;
                            break;
                        }
                        return astatus;
                    }
                    start_idx = k + 1U;
                    current = g_dir_cache[slot].handle;
                    current_cached = 1;
                }
            }
        }
        if (cache_stale) continue;
        if (!current) {
            NevaStatus open_status = NEVA_STATUS_OK;
            current = vfsd_mount_root_handle(mount, &open_status);
            if (!current) return open_status;
            current_cached = 1;
            if (enforce_posix && caller_euid != 0U) {
                NevaStatus astatus = vfsd_check_object_access(
                    current, caller_euid, caller_egid,
                    HANDLE_RIGHT_LOOKUP, 1, NULL);
                if (astatus != NEVA_STATUS_OK) {
                    if (attempt == 0 && vfsd_is_stale_handle_status(astatus)) {
                        vfsd_invalidate_mount_cache(mount);
                        continue;
                    }
                    return astatus;
                }
            }
        }

        int retry = 0;
        if (enforce_posix && !mount->batch_unsupported && count > start_idx + 1U) {
            uint32_t batch_handle = 0U;
            NevaStatus bstatus = provider_lookup_batch(
                current, components, start_idx, count,
                client_rights, resolve_flags,
                caller_euid, caller_egid, &batch_handle);
            if (bstatus == NEVA_STATUS_OK) {
                if (!current_cached) (void)sys_handle_close(current);
                if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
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
                *reply_handle = batch_handle;
                return NEVA_STATUS_OK;
            }
            if (bstatus == NEVA_STATUS_NOT_SUPPORTED) {
                mount->batch_unsupported = 1;
            } else {
                if (!current_cached) (void)sys_handle_close(current);
                if (current_cached && attempt == 0
                    && vfsd_is_stale_handle_status(bstatus)) {
                    vfsd_invalidate_mount_cache(mount);
                    continue;
                }
                return bstatus;
            }
        }
        for (uint32_t i = start_idx; i < count; i++) {
            uint32_t next = 0U;
            int is_final = (i + 1U == count);
            uint32_t rights = !is_final
                ? VFSD_NAMESPACE_RIGHTS_MASK
                : client_rights;
            NevaStatus status = provider_lookup_ex(
                current, &components[i], rights,
                is_final ? resolve_flags : 0U,
                enforce_posix, caller_euid, caller_egid, &next);
            if (!current_cached) (void)sys_handle_close(current);
            if (status != NEVA_STATUS_OK) {
                if (current_cached && attempt == 0
                    && vfsd_is_stale_handle_status(status)) {
                    vfsd_invalidate_mount_cache(mount);
                    retry = 1;
                    break;
                }
                return status;
            }
            current = next;
            current_cached = 0;
            if (!is_final) {
                uint32_t obj_type = 0U;
                NevaStatus astatus = enforce_posix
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
                if (astatus != NEVA_STATUS_OK) {
                    (void)sys_handle_close(current);
                    return astatus;
                }
                if (cacheable_root) {
                    char prefix[VFSD_DIR_CACHE_PATH_MAX];
                    uint16_t prefix_len = 0U;
                    if (vfsd_format_prefix(components, first, i,
                                           prefix, &prefix_len) == 0) {
                        vfsd_dir_cache_put(mount, prefix, prefix_len, current);
                        current_cached = 1;
                    }
                }
            } else if (enforce_posix
                       && (client_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
                // Defense-in-depth check on the exact minted handle; fsd also
                // enforces atomic POSIX DAC for delegated credentials on lookup.
                NevaStatus astatus = vfsd_check_object_access(
                    current, caller_euid, caller_egid, client_rights, 0,
                    NULL);
                if (astatus != NEVA_STATUS_OK) {
                    (void)sys_handle_close(current);
                    return astatus;
                }
            }
        }
        if (retry) continue;

        if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
            NevaRemoteObjectInfoV2 remote;
            if ((NevaStatus)(int64_t)sys_rpc(
                    current, REMOTE_OBJECT_RPC_QUERY,
                    (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
                || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY) {
                (void)sys_handle_close(current);
                return NEVA_STATUS_NOT_FOUND;
            }
        }
        *reply_handle = current;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_STALE;
}

NevaStatus vfsd_resolve_path(const NevaFsResolveV1* request,
                             uint32_t payload_length,
                             uint16_t caller_euid, uint16_t caller_egid,
                             uint32_t* reply_handle) {
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (vfsd_split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VfsMount* mount = find_mount(&components[0]);
    if (!mount) return NEVA_STATUS_NOT_FOUND;
    if (mount->synthetic) {
        return resolve_synthetic(mount, components, count,
                                 request->requested_rights,
                                 request->resolve_flags, reply_handle);
    }
    return resolve_provider_path(
        mount, components, 1, count, request->requested_rights,
        request->resolve_flags, caller_euid, caller_egid, reply_handle);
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

NevaStatus vfsd_resolve_system_ro(const NevaFsResolveV1* request,
                                  uint32_t payload_length,
                                  uint16_t caller_euid, uint16_t caller_egid,
                                  uint32_t* reply_handle) {
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (vfsd_split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((request->requested_rights & ~VFSD_SYSTEM_RO_REQUEST_RIGHTS) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (vfsd_system_ro_path_forbidden(components, count)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return resolve_provider_path(
        &g_mounts[2], components, 0, count, request->requested_rights,
        request->resolve_flags, caller_euid, caller_egid, reply_handle);
}

NevaStatus vfsd_resolve_account_ro(const NevaFsResolveV1* request,
                                   uint32_t payload_length,
                                   uint16_t caller_euid, uint16_t caller_egid,
                                   uint32_t* reply_handle) {
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (vfsd_split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (components[0].length != 3
        || !bytes_equal(components[0].bytes, "etc", 3)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if ((request->requested_rights & ~VFSD_ACCOUNT_RO_REQUEST_RIGHTS) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    return resolve_provider_path(
        &g_mounts[2], components, 0, count, request->requested_rights,
        request->resolve_flags, caller_euid, caller_egid, reply_handle);
}

static NevaStatus resolve_private_tmp(
        uint16_t unit, const VfsComponent components[VFSD_COMPONENT_MAX],
        uint32_t count, const NevaFsResolveV1* request,
        uint32_t* reply_handle) {
    if ((request->requested_rights
         & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (count == 1) {
        uint32_t methods = vfsd_private_tmp_dir_methods(
            request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        *reply_handle = vfsd_mint_object(
            NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            VFSD_TMP_DIRECTORY_BASE + unit + 1U, methods);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (count != 2) return NEVA_STATUS_NOT_FOUND;
    if ((request->resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
        return NEVA_STATUS_NOT_FOUND;
    }
    for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
        VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
        if (!temporary->present || components[1].length != temporary->name_length
            || !bytes_equal(components[1].bytes, temporary->name, components[1].length)) {
            continue;
        }
        uint32_t methods = vfsd_private_tmp_file_methods(request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        *reply_handle = vfsd_mint_object(
            NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
            vfsd_private_tmp_file_object_id(unit, slot, temporary->generation),
            methods);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    return NEVA_STATUS_NOT_FOUND;
}

NevaStatus vfsd_resolve_unit_namespace(
        uint16_t unit, const NevaFsResolveV1* request,
        uint32_t payload_length, uint16_t caller_euid, uint16_t caller_egid,
        uint32_t* reply_handle) {
    if (unit >= g_manifest.unit_count
        || g_manifest.units[unit].kind != INIT_UNIT_SERVICE) {
        return NEVA_STATUS_STALE;
    }
    VfsComponent components[VFSD_COMPONENT_MAX];
    uint32_t count = 0;
    if (vfsd_split_path(request, payload_length, components, &count) < 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (g_manifest.units[unit].private_tmp && components[0].length == 3
        && bytes_equal(components[0].bytes, "tmp", 3)) {
        return resolve_private_tmp(
            unit, components, count, request, reply_handle);
    }
    uint32_t target_count = 0;
    const InitFsRule* rule = matching_rule(
        unit, components, count, &target_count);
    if (!rule) {
        return g_manifest.units[unit].root_mode == INIT_ROOT_SYSTEM_RO
            ? vfsd_resolve_system_ro(request, payload_length, caller_euid,
                                     caller_egid, reply_handle)
            : NEVA_STATUS_NOT_FOUND;
    }
    if ((request->requested_rights
         & ~(rule->rights | VFSD_REQUEST_META_RIGHTS)) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    VfsComponent provider_components[VFSD_COMPONENT_MAX];
    uint32_t source_count = 0;
    if (split_manifest_path(rule->source, provider_components,
                            &source_count) < 0
        || source_count + count - target_count > VFSD_COMPONENT_MAX) {
        return NEVA_STATUS_BAD_STATE;
    }
    for (uint32_t part = target_count; part < count; part++) {
        provider_components[source_count++] = components[part];
    }
    if (source_count == 0) return NEVA_STATUS_NOT_FOUND;
    return resolve_provider_path(
        &g_mounts[2], provider_components, 0, source_count,
        request->requested_rights, request->resolve_flags,
        caller_euid, caller_egid, reply_handle);
}

