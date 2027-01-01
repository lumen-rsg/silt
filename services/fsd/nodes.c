#include "fsd_internal.h"

void fsd_set_node(FsdState* state, uint32_t index, const char* name,
                  uint8_t parent, uint8_t kind, uint64_t sector,
                  uint64_t size, uint32_t mode) {
    state->nodes[index] = (FsdNode){
        .name = name,
        .name_length = (uint8_t)strlen(name),
        .parent = parent,
        .kind = kind,
        .active = 1,
        .start_sector = sector,
        .size = size,
        .mode = mode,
        .generation = 1,
    };
}

uint64_t fsd_node_object_id(const FsdState* state, uint32_t node, uint64_t offset) {
    uint64_t generation = node >= FSD_TREE_NODE_BASE ? state->nodes[node].generation : 0;
    return state->provider_id + offset + node + (generation << 16);
}

uint32_t fsd_method_mask(uint32_t first, uint32_t last) {
    uint32_t mask = 0;
    for (uint32_t method = first; method <= last; method++) {
        mask |= 1U << (method - 1U);
    }
    return mask;
}

uint32_t fsd_mint_object(uint32_t port, uint32_t type,
                         uint64_t interface_id, uint64_t object_id,
                         uint32_t methods) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .object_type = type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t handle = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return handle > 0 && handle <= UINT32_MAX ? (uint32_t)handle : 0;
}

static uint32_t fsd_ensure_epoch_ro_handle(FsdState* state) {
    if (!state) return 0U;
    if (!state->epoch_page) {
        int64_t sh = sys_shm_create(USER_PAGE_SIZE);
        if (sh <= 0 || sh > UINT32_MAX) return 0U;
        void* mapped = sys_shm_map((uint32_t)sh);
        if (!mapped || mapped == (void*)-1) {
            (void)sys_handle_close((uint32_t)sh);
            return 0U;
        }
        FsdEpochPageV1* ep = (FsdEpochPageV1*)mapped;
        __atomic_store_n(&ep->ns_epoch, 1U, __ATOMIC_RELAXED);
        __atomic_store_n(&ep->dac_epoch, 1U, __ATOMIC_RELAXED);
        __atomic_store_n(&ep->version, 1U, __ATOMIC_RELAXED);
        __atomic_store_n(&ep->magic, FSD_EPOCH_MAGIC, __ATOMIC_RELEASE);
        state->epoch_shm_handle = (uint32_t)sh;
        state->epoch_page = ep;
    }
    if (!state->epoch_shm_handle || !state->epoch_page) return 0U;
    return sys_handle_dup(
        state->epoch_shm_handle,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT);
}

NevaStatus fsd_serve_mount(FsdState* state, uint32_t port,
                           const NevaServiceInvocation* call,
                           uint32_t* reply_handle) {
    fsd_lock(state);
    state->provider_id = call->object_id;
    uint64_t root_object_id = state->provider_id + FSD_DIRECTORY_OBJECT_OFFSET;
    uint32_t root_gen = 1;
    if (state->nevfs_native) {
        NevfsInode root_inode;
        if (nevfs_validate_inode(&state->nevfs, NEVFS_ROOT_INO, 0,
                                 NEVFS_KIND_DIRECTORY, &root_inode) != NEVFS_OK) {
            fsd_unlock(state);
            return NEVA_STATUS_IO;
        }
        root_gen = root_inode.generation;
        root_object_id = fsd_nevfs_object_id(
            FSD_NEVFS_DIR_TAG, NEVFS_ROOT_INO, root_gen);
    } else if (state->fat32_dynamic) {
        root_object_id = fsd_fat32_root_object_id(state);
    } else if (state->ext4_dynamic) {
        root_object_id = fsd_ext4_root_object_id(state);
    }
    if (call->method == MOUNT_PROVIDER_RPC_QUERY
        && call->payload_length == sizeof(NevaMountProviderInfoV1)) {
        NevaMountProviderInfoV1* info =
            (NevaMountProviderInfoV1*)(uintptr_t)call->arg0;
        uint64_t req_reserved = info->reserved;
        *info = (NevaMountProviderInfoV1){
            .magic = NEVA_MOUNT_PROVIDER_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .root_object_id = root_object_id,
            .volume_generation = state->volume_generation,
            .root_generation = root_gen,
            .flags = state->kind == FSD_NEVFS
                ? NEVA_MOUNT_FLAG_EXECUTABLE : NEVA_MOUNT_FLAG_READ_ONLY,
            .health_generation = state->health_generation,
        };
        info->volume_identity[0] = (uint8_t)state->kind;
        if (req_reserved == FSD_EPOCH_REQ_MAGIC && call->caller_euid == 0U) {
            uint32_t ro_epoch = fsd_ensure_epoch_ro_handle(state);
            if (ro_epoch) {
                *reply_handle = ro_epoch;
                info->reserved = FSD_EPOCH_REQ_MAGIC;
            }
        }
        fsd_unlock(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == MOUNT_PROVIDER_RPC_OPEN_ROOT
        && call->payload_length == 0) {
        uint32_t methods;
        uint64_t mint_id = root_object_id;
        if (call->arg0 != 0) {
            uint32_t req = (uint32_t)call->arg0 & ~HANDLE_RIGHT_MOUNT_ADMIN;
            methods = fsd_directory_method_mask(state, req);
            if (!methods) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            if (state->nevfs_native) {
                uint64_t caps = fsd_dir_caps_from_rights(req) & ~FSD_DIR_CAP_ADMIN;
                mint_id = fsd_nevfs_dir_object_id(NEVFS_ROOT_INO, root_gen, caps);
            }
        } else {
            methods = state->kind == FSD_NEVFS
                ? fsd_method_mask(DIRECTORY_RPC_QUERY, DIRECTORY_RPC_SYNC)
                : (fsd_method_mask(DIRECTORY_RPC_QUERY, DIRECTORY_RPC_ENUMERATE)
                   | (1U << (DIRECTORY_RPC_SYNC - 1U)));
            if (state->nevfs_native) {
                mint_id = fsd_nevfs_dir_object_id(
                    NEVFS_ROOT_INO, root_gen,
                    FSD_DIR_CAP_READ | FSD_DIR_CAP_WRITE
                        | FSD_DIR_CAP_EXEC | FSD_DIR_CAP_ADMIN);
            }
        }
        *reply_handle = fsd_mint_object(
            port, NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            mint_id, methods);
        fsd_unlock(state);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (call->method == MOUNT_PROVIDER_RPC_HEALTH
        && call->payload_length == sizeof(NevaMountHealthV1)) {
        NevaMountHealthV1* health =
            (NevaMountHealthV1*)(uintptr_t)call->arg0;
        *health = (NevaMountHealthV1){
            .magic = NEVA_MOUNT_HEALTH_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*health),
            .state = NEVA_MOUNT_HEALTH_READY,
            .generation = state->health_generation,
            .total_blocks = (state->kind == FSD_NEVFS && state->nevfs_native)
                ? state->nevfs.blocks_count : 0,
            .free_blocks = (state->kind == FSD_NEVFS && state->nevfs_native)
                ? state->nevfs.free_blocks : 0,
            .total_inodes = (state->kind == FSD_NEVFS && state->nevfs_native)
                ? state->nevfs.inodes_count : 0,
            .free_inodes = (state->kind == FSD_NEVFS && state->nevfs_native)
                ? state->nevfs.free_inodes : 0,
        };
        fsd_unlock(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == MOUNT_PROVIDER_RPC_FLUSH
        && call->payload_length == 0) {
        if (state->nevfs_native) {
            fsd_reap_orphans(state, port, 1);
            fsd_unlock(state);
            return fsd_nevfs_sync_unlocked(state) == NEVFS_OK
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        uint32_t vol = state->volume;
        uint32_t vol_gen = state->volume_generation;
        fsd_unlock(state);
        NevaBlockFlushV1 flush = {
            .magic = NEVA_BLOCK_FLUSH_MAGIC,
            .version = NEVA_BLOCK_ABI_VERSION,
            .size = sizeof(flush),
            .expected_volume_generation = vol_gen,
        };
        return sys_service_call(
            vol, BLOCK_VOLUME_RPC_FLUSH,
            (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
            NEVA_DEADLINE_INFINITE).status;
    }
    if (call->method == MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT
        && call->payload_length == 0) {
        if (state->kind != FSD_NEVFS) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (state->nevfs_native) {
            fsd_reap_orphans(state, port, 1);
            fsd_unlock(state);
            return fsd_nevfs_sync_unlocked(state) == NEVFS_OK
                ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        int rc = fsd_journal_stage(state);
        fsd_unlock(state);
        return rc == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    fsd_unlock(state);
    return NEVA_STATUS_NOT_SUPPORTED;
}

int fsd_node_is_executable(const FsdState* state, uint32_t node) {
    return state && state->kind == FSD_NEVFS && node < FSD_NODE_MAX
        && node != FSD_OVERLAY_NODE && node < FSD_TREE_NODE_BASE && state->nodes[node].active
        && state->nodes[node].kind == NEVA_FS_KIND_FILE
        && (state->nodes[node].mode & 0111U) != 0;
}

uint32_t fsd_file_method_mask(const FsdState* state, uint32_t node,
                              uint32_t requested_rights) {
    uint32_t methods = 0;
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_QUERY - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_READ_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (FSD_FILE_RPC_LOCK - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if (state->kind == FSD_NEVFS && (node == FSD_OVERLAY_NODE || node >= FSD_TREE_NODE_BASE)
        && (requested_rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (FSD_FILE_RPC_LOCK - 1U));
    }
    if (state->kind == FSD_NEVFS && node >= FSD_TREE_NODE_BASE
        && (requested_rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
    }
    if (fsd_node_is_executable(state, node)
        && (requested_rights & HANDLE_RIGHT_EXECUTE_MAP) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_OPEN_PAGER - 1U);
    }
    if (state->kind == FSD_NEVFS && node == FSD_OVERLAY_NODE
        && (requested_rights & (HANDLE_RIGHT_READ_DATA
                                | HANDLE_RIGHT_WRITE_DATA))
               == (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA)) {
        methods |= 1U << (REMOTE_FILE_RPC_OPEN_PAGER - 1U);
    }
    return methods;
}

uint32_t fsd_directory_method_mask(const FsdState* state,
                                   uint32_t requested_rights) {
    uint32_t methods = 0;
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (DIRECTORY_RPC_QUERY - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_LOOKUP) != 0) {
        methods |= 1U << (DIRECTORY_RPC_LOOKUP - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_ENUMERATE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_ENUMERATE - 1U);
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_CREATE) != 0) {
        methods |= (1U << (DIRECTORY_RPC_CREATE - 1U))
            | (1U << (DIRECTORY_RPC_SYMLINK - 1U));
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_REMOVE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_REMOVE - 1U);
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_RENAME_LINK) != 0) {
        methods |= (1U << (DIRECTORY_RPC_RENAME - 1U))
            | (1U << (DIRECTORY_RPC_LINK - 1U));
    }
    if (state->kind == FSD_NEVFS
        && (requested_rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_SET_METADATA - 1U);
    }
    if (methods != 0U) {
        methods |= 1U << (DIRECTORY_RPC_SYNC - 1U);
    }
    return methods;
}

// Directory entries retain their names; regular-file capabilities and pager
// bindings use the first node for the same NevFS inode. Hard links must not
// consume separate executable bindings or report different file identities.
uint32_t fsd_node_identity(const FsdState* state, uint32_t node) {
    uint32_t inode = state->nodes[node].disk_inode;
    if (state->kind != FSD_NEVFS || !inode
        || state->nodes[node].kind != NEVA_FS_KIND_FILE) return node;
    for (uint32_t index = 1; index < node; index++) {
        if (state->nodes[index].active && state->nodes[index].kind == NEVA_FS_KIND_FILE
            && state->nodes[index].disk_inode == inode) return index;
    }
    return node;
}

uint32_t fsd_mint_node(FsdState* state, uint32_t port, uint32_t node,
                       uint32_t requested_rights) {
    if (node >= FSD_NODE_MAX || !state->nodes[node].active) return 0;
    node = fsd_node_identity(state, node);
    if (state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY) {
        return fsd_mint_object(
            port, NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            fsd_node_object_id(state, node, FSD_DIRECTORY_OBJECT_OFFSET),
            fsd_directory_method_mask(state, requested_rights));
    }
    return fsd_mint_object(
        port, NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        fsd_node_object_id(state, node, FSD_FILE_OBJECT_OFFSET),
        fsd_file_method_mask(state, node, requested_rights));
}

uint64_t fsd_dir_caps_from_rights(uint32_t rights) {
    uint64_t caps = 0;
    if ((rights & (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                   | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ)) != 0) {
        caps |= FSD_DIR_CAP_READ;
    }
    if ((rights & (HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                   | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK
                   | HANDLE_RIGHT_METADATA_WRITE)) != 0) {
        caps |= FSD_DIR_CAP_WRITE;
    }
    if ((rights & HANDLE_RIGHT_EXECUTE_MAP) != 0) {
        caps |= FSD_DIR_CAP_EXEC;
    }
    if ((rights & HANDLE_RIGHT_MOUNT_ADMIN) != 0) {
        caps |= FSD_DIR_CAP_ADMIN;
    }
    return caps;
}

uint32_t fsd_dir_allowed_rights(uint64_t dir_caps) {
    uint32_t allowed = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT;
    if ((dir_caps & FSD_DIR_CAP_ADMIN) != 0) {
        return allowed | HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
            | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
            | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE
            | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE
            | HANDLE_RIGHT_MOUNT_ADMIN;
    }
    if ((dir_caps & FSD_DIR_CAP_READ) != 0) {
        allowed |= HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
            | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ;
    }
    if ((dir_caps & FSD_DIR_CAP_WRITE) != 0) {
        allowed |= HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
            | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK
            | HANDLE_RIGHT_METADATA_WRITE;
    }
    if ((dir_caps & FSD_DIR_CAP_EXEC) != 0) {
        allowed |= HANDLE_RIGHT_EXECUTE_MAP;
    }
    return allowed;
}

uint32_t fsd_nevfs_file_method_mask(const NevfsInode* inode,
                                    uint32_t requested_rights) {
    uint32_t methods = 0;
    if ((inode->mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK) {
        if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
            methods |= (1U << (REMOTE_FILE_RPC_QUERY - 1U))
                | (1U << (REMOTE_FILE_RPC_READLINK - 1U))
                | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
        }
        if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
            methods |= (1U << (REMOTE_FILE_RPC_READLINK - 1U))
                | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
        }
        if ((requested_rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
            methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
        }
        return methods;
    }
    if ((requested_rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_QUERY - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_READ_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (FSD_FILE_RPC_LOCK - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if ((requested_rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (FSD_FILE_RPC_LOCK - 1U));
    }
    if ((requested_rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
    }
    if ((requested_rights & HANDLE_RIGHT_READ_DATA) != 0
        || ((inode->mode & 0111U) != 0
            && (requested_rights & HANDLE_RIGHT_EXECUTE_MAP) != 0)) {
        methods |= 1U << (REMOTE_FILE_RPC_OPEN_PAGER - 1U);
    }
    return methods;
}

uint32_t fsd_mint_nevfs_inode_caps(FsdState* state, uint32_t port, uint32_t ino,
                                   const NevfsInode* inode,
                                   uint32_t requested_rights,
                                   uint64_t dir_caps) {
    if ((inode->mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR) {
        uint32_t methods = fsd_directory_method_mask(state, requested_rights);
        if (!methods) return 0;
        return fsd_mint_object(
            port, NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            fsd_nevfs_dir_object_id(ino, inode->generation, dir_caps),
            methods);
    }
    uint32_t methods = fsd_nevfs_file_method_mask(inode, requested_rights);
    if (!methods) return 0;
    int is_symlink = (inode->mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK;
    uint64_t file_caps = (!is_symlink
                          && (requested_rights & HANDLE_RIGHT_WRITE_DATA) != 0)
        ? FSD_DIR_CAP_WRITE : 0ULL;
    return fsd_mint_object(
        port, NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        fsd_nevfs_object_id_caps(FSD_NEVFS_FILE_TAG, ino, inode->generation,
                                 file_caps),
        methods);
}

uint32_t fsd_mint_nevfs_inode(FsdState* state, uint32_t port, uint32_t ino,
                              const NevfsInode* inode,
                              uint32_t requested_rights) {
    return fsd_mint_nevfs_inode_caps(
        state, port, ino, inode, requested_rights,
        fsd_dir_caps_from_rights(requested_rights) & ~FSD_DIR_CAP_ADMIN);
}

static int orphan_is_unreferenced(const FsdState* state, uint32_t port,
                                  FsdOrphan o) {
    static const uint64_t cap_variants[2] = { 0ULL, FSD_DIR_CAP_WRITE };
    for (uint32_t i = 0U; i < 2U; i++) {
        uint64_t file_oid = fsd_nevfs_object_id_caps(
            FSD_NEVFS_FILE_TAG, o.ino, o.gen, cap_variants[i]);
        int64_t file_refs = (int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_COUNT_REMOTE,
            file_oid, NEVA_OBJECT_TYPE_REMOTE_FILE);
        if (file_refs != 0) return 0;
    }
    if (fsd_pager_bloom_test(state, o.ino)) {
        for (uint32_t i = 0U; i < 2U; i++) {
            uint64_t pager_oid = fsd_nevfs_object_id_caps(
                FSD_NEVFS_PAGER_TAG, o.ino, o.gen, cap_variants[i]);
            int64_t pager_refs = (int64_t)sys_rpc(
                port, SERVICE_PORT_RPC_COUNT_REMOTE,
                pager_oid, NEVA_OBJECT_TYPE_PAGER_FILE);
            if (pager_refs != 0) return 0;
        }
    }
    return 1;
}

void fsd_reap_orphans(FsdState* state, uint32_t port, int force_all) {
    if (!state || !state->nevfs_native || state->orphan_count == 0U) return;
    if (!force_all) {
        // Amortize orphan checks on normal mutations: inspect at most 2 slots
        // round-robin and reap at most 1 dead orphan per call.
        uint32_t max_checks = state->orphan_count < 2U ? state->orphan_count : 2U;
        for (uint32_t c = 0U; c < max_checks && state->orphan_count > 0U; c++) {
            if (state->orphan_cursor >= state->orphan_count) {
                state->orphan_cursor = 0U;
            }
            uint32_t idx = state->orphan_cursor;
            FsdOrphan o = state->orphans[idx];
            if (orphan_is_unreferenced(state, port, o)
                && nevfs_reap_orphan(&state->nevfs, o.ino, o.gen) == NEVFS_OK) {
                fsd_pager_invalidate_inode(state, o.ino);
                fsd_file_locks_clear_inode(state, o.ino);
                state->orphans[idx] = state->orphans[--state->orphan_count];
                return;
            }
            state->orphan_cursor = idx + 1U;
        }
        return;
    }
    uint32_t keep = 0U;
    for (uint32_t i = 0U; i < state->orphan_count; i++) {
        FsdOrphan o = state->orphans[i];
        if (orphan_is_unreferenced(state, port, o)
            && nevfs_reap_orphan(&state->nevfs, o.ino, o.gen) == NEVFS_OK) {
            fsd_pager_invalidate_inode(state, o.ino);
            fsd_file_locks_clear_inode(state, o.ino);
            continue;
        }
        state->orphans[keep++] = o;
    }
    state->orphan_count = keep;
    state->orphan_cursor = 0U;
}

int fsd_directory_node(const FsdState* state, uint64_t object_id) {
    uint64_t base = state->provider_id + FSD_DIRECTORY_OBJECT_OFFSET;
    if (object_id < base) return -1;
    uint32_t node = (uint32_t)((object_id - base) & 0xFFFFU);
    if (node >= FSD_NODE_MAX || object_id != fsd_node_object_id(state, node, FSD_DIRECTORY_OBJECT_OFFSET)) return -1;
    return state->nodes[node].active
            && state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
        ? (int)node : -1;
}

int fsd_file_node(const FsdState* state, uint64_t object_id) {
    uint64_t base = state->provider_id + FSD_FILE_OBJECT_OFFSET;
    if (object_id < base) return -1;
    uint32_t node = (uint32_t)((object_id - base) & 0xFFFFU);
    if (node >= FSD_NODE_MAX || object_id != fsd_node_object_id(state, node, FSD_FILE_OBJECT_OFFSET)) return -1;
    return state->nodes[node].active
            && state->nodes[node].kind == NEVA_FS_KIND_FILE
        ? (int)node : -1;
}

int fsd_find_child(FsdState* state, uint32_t parent,
                   const uint8_t* name, uint16_t length) {
    for (uint32_t node = 1; node < FSD_NODE_MAX; node++) {
        if (state->nodes[node].active && state->nodes[node].parent == parent
            && state->nodes[node].name_length == length
            && fsd_bytes_equal(name, state->nodes[node].name, length)) {
            return (int)node;
        }
    }
    return state->kind == FSD_NEVFS
            && fsd_overlay_lookup(state, parent, name, length)
        ? (int)FSD_OVERLAY_NODE : -1;
}
