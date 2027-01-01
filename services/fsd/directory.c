#include "fsd_internal.h"

static NevaStatus serve_enumerate(FsdState* state, uint32_t parent,
                                  const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(NevaDirectoryEnumerateV1)
        || !call->handle) return NEVA_STATUS_INVALID_ARGUMENT;
    NevaDirectoryEnumerateV1* request =
        (NevaDirectoryEnumerateV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_DIRECTORY_ENUM_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->entry_capacity == 0
        || request->entry_capacity > NEVA_FS_ENUM_MAX
        || request->data_offset > FSD_FILE_IO_BYTES
        || request->data_length > FSD_FILE_IO_BYTES - request->data_offset
        || (uint32_t)request->entry_capacity
               * sizeof(NevaDirectoryEntryV1) > request->data_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, request->data_offset, request->data_length, 1);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
    uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    uint8_t* output = mapping + request->data_offset;
    uint32_t count = 0;
    uint32_t name_cursor = request->entry_capacity
        * sizeof(NevaDirectoryEntryV1);
    for (uint32_t node = 1; node < FSD_NODE_MAX
         && count < request->entry_capacity; node++) {
        if (!state->nodes[node].active || state->nodes[node].parent != parent
            || (node == FSD_OVERLAY_NODE && state->kind == FSD_NEVFS)) continue;
        uint32_t name_length = state->nodes[node].name_length;
        if (name_cursor + name_length > request->data_length) break;
        NevaDirectoryEntryV1* entry =
            &((NevaDirectoryEntryV1*)output)[count++];
        *entry = (NevaDirectoryEntryV1){
            .object_id = state->provider_id
                + (state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
                       ? FSD_DIRECTORY_OBJECT_OFFSET : FSD_FILE_OBJECT_OFFSET)
                + fsd_node_identity(state, node),
            .object_generation = state->nodes[node].generation,
            .kind = state->nodes[node].kind,
            .name_length = (uint16_t)name_length,
            .name_offset = request->data_offset + name_cursor,
            .rights = state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
                ? HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                : HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
            .byte_size = state->nodes[node].size,
            .cookie = node + 1U,
        };
        memcpy(output + name_cursor, state->nodes[node].name, name_length);
        name_cursor += name_length;
    }
    request->entry_count = (uint16_t)count;
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return NEVA_STATUS_OK;
}

static int fsd_valid_component_name(const uint8_t* name, uint16_t length) {
    if (!name || length == 0 || length > NEVA_FS_COMPONENT_MAX) return 0;
    for (uint16_t i = 0; i < length; i++) {
        if (name[i] < 0x20U || name[i] > 0x7EU
            || name[i] == '/' || name[i] == '\\') return 0;
    }
    if ((length == 1U && name[0] == '.')
        || (length == 2U && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    return 1;
}

static int fsd_posix_access_ok(uint16_t euid, uint16_t egid,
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

static uint32_t fsd_rights_to_rwx(uint32_t rights, int is_dir) {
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

static int fsd_check_inode_dac(uint16_t euid, uint16_t egid,
                               const NevfsInode* inode, uint32_t rights) {
    int is_dir = (inode->mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR;
    if ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0
        && euid != 0U && (uint32_t)euid != inode->uid) {
        return 0;
    }
    uint32_t need = fsd_rights_to_rwx(rights, is_dir);
    return fsd_posix_access_ok(euid, egid, inode->uid, inode->gid,
                               inode->mode, need, is_dir);
}

static int valid_symlink_mutation(const NevaServiceInvocation* call,
                                  NevaFsMutationV1** request,
                                  uint8_t** name, uint8_t** target,
                                  uint16_t* target_len_out) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    uint64_t target_off = (*request)->reserved[0];
    uint64_t target_len = (*request)->reserved[1];
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->kind != NEVA_FS_KIND_SYMLINK
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0
        || (*request)->name_length > NEVA_FS_COMPONENT_MAX
        || target_len == 0ULL
        || target_len > NEVA_FS_PATH_MAX
        || target_len > NEVFS_BLOCK_SIZE
        || target_off != sizeof(**request) + (uint64_t)(*request)->name_length
        || (uint64_t)call->payload_length != target_off + target_len) {
        return 0;
    }
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    *target = (uint8_t*)(*request) + (size_t)target_off;
    if (!fsd_valid_component_name(*name, (*request)->name_length)) return 0;
    for (uint16_t i = 0U; i < (uint16_t)target_len; i++) {
        if ((*target)[i] == 0U) return 0;
    }
    *target_len_out = (uint16_t)target_len;
    return 1;
}

static int valid_mutation(const NevaServiceInvocation* call,
                          NevaFsMutationV1** request, uint8_t** name) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0 || (*request)->name_length > NEVA_FS_COMPONENT_MAX
        || call->payload_length
               != sizeof(**request) + (*request)->name_length) return 0;
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    return fsd_valid_component_name(*name, (*request)->name_length);
}

static NevaStatus tree_mutation(FsdState* state, uint32_t port, uint32_t parent,
                                const NevaServiceInvocation* call, NevaFsMutationV1* request,
                                const uint8_t* name, uint32_t* reply_handle) {
    FsdTree* tree = &state->tree;
    if (tree->failed) return NEVA_STATUS_IO;
    if (request->expected_directory_generation != state->directory_generation) return NEVA_STATUS_STALE;
    int child = fsd_find_child(state, parent, name, request->name_length);
    tree->next = tree->current;
    uint32_t index = FSD_TREE_NODES;
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->name_length > 31) return NEVA_STATUS_INVALID_ARGUMENT;
        if (child >= 0) return NEVA_STATUS_ALREADY_EXISTS;
        if (request->kind != NEVA_FS_KIND_FILE && request->kind != NEVA_FS_KIND_DIRECTORY)
            return NEVA_STATUS_NOT_SUPPORTED;
        for (uint32_t i = 0; i < FSD_TREE_NODES; i++) {
            if (!tree->next.nodes[i].kind && tree->next.nodes[i].generation < UINT32_MAX) { index = i; break; }
        }
        if (index == FSD_TREE_NODES) return NEVA_STATUS_LIMIT_REACHED;
        uint32_t slot = 0;
        if (request->kind == NEVA_FS_KIND_FILE) {
            uint32_t used = 0;
            for (uint32_t i = 0; i < FSD_TREE_NODES; i++)
                if (tree->next.nodes[i].kind == NEVA_FS_KIND_FILE) used |= 1U << tree->next.nodes[i].data_slot;
            while (slot < FSD_TREE_FILES && (used & (1U << slot))) slot++;
            if (slot == FSD_TREE_FILES) return NEVA_STATUS_LIMIT_REACHED;
            memset(tree->next.data[slot], 0, FSD_TREE_FILE_BYTES);
        }
        uint32_t generation = tree->next.nodes[index].generation + 1U;
        tree->next.nodes[index] = (FsdTreeNode){.generation = generation, .parent = (uint16_t)parent,
            .kind = request->kind, .data_slot = (uint8_t)slot, .mode = request->mode & 0777U};
        memcpy(tree->next.nodes[index].name, name, request->name_length);
    } else {
        if (child < 0) return NEVA_STATUS_NOT_FOUND;
        if ((uint32_t)child < FSD_TREE_NODE_BASE) return NEVA_STATUS_ACCESS_DENIED;
        index = (uint32_t)child - FSD_TREE_NODE_BASE;
        if (request->kind != tree->next.nodes[index].kind) return NEVA_STATUS_INVALID_ARGUMENT;
        for (uint32_t i = 1; i < FSD_NODE_MAX; i++)
            if (state->nodes[i].active && state->nodes[i].parent == (uint32_t)child) return NEVA_STATUS_BUSY;
        // The next create advances the lifetime generation. Old capabilities
        // can never address the replacement, even after slot reuse.
        tree->next.nodes[index].kind = 0;
    }
    if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
    fsd_tree_publish(state);
    state->directory_generation++;
    fsd_epoch_bump_ns(state);
    if (call->method == DIRECTORY_RPC_REMOVE
        && request->kind == NEVA_FS_KIND_DIRECTORY) {
        fsd_epoch_bump_dac(state);
    }
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->name_length > 31) return NEVA_STATUS_INVALID_ARGUMENT;
        *reply_handle = fsd_mint_node(state, port, FSD_TREE_NODE_BASE + index, request->requested_rights);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    return NEVA_STATUS_OK;
}

static NevaStatus mutate_create_remove(FsdState* state, uint32_t port,
                                       uint32_t parent,
                                       const NevaServiceInvocation* call,
                                       uint32_t* reply_handle) {
    NevaFsMutationV1* request;
    uint8_t* name;
    if (!valid_mutation(call, &request, &name)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int child = fsd_find_child(state, parent, name, request->name_length);
    if (state->tree.enabled && (call->method == DIRECTORY_RPC_CREATE
            || child >= (int)FSD_TREE_NODE_BASE)) {
        return tree_mutation(state, port, parent, call, request, name, reply_handle);
    }
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->name_length > 31) return NEVA_STATUS_INVALID_ARGUMENT;
        if (request->kind != NEVA_FS_KIND_FILE
            || state->overlay.primary_present || state->overlay.link_present
            || fsd_find_child(state, parent, name, request->name_length) >= 0) {
            return NEVA_STATUS_ALREADY_EXISTS;
        }
        memset(&state->overlay, 0, sizeof(state->overlay));
        state->overlay.primary_present = 1;
        state->overlay.parent = (uint8_t)parent;
        state->overlay.primary_length = (uint8_t)request->name_length;
        memcpy(state->overlay.primary, name, request->name_length);
        state->nodes[FSD_OVERLAY_NODE] = (FsdNode){
            .name = state->overlay.primary,
            .name_length = state->overlay.primary_length,
            .parent = (uint8_t)parent,
            .kind = NEVA_FS_KIND_FILE,
            .active = 1,
            .mode = request->mode & 0777U,
            .generation = 1,
        };
        if (fsd_journal_commit(state) < 0) return NEVA_STATUS_IO;
        state->directory_generation++;
        fsd_epoch_bump_ns(state);
        *reply_handle = fsd_mint_node(
            state, port, FSD_OVERLAY_NODE, request->requested_rights);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (!fsd_overlay_lookup(state, parent, name, request->name_length)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (state->overlay.primary_present
        && fsd_overlay_name_equal(state->overlay.primary,
                              state->overlay.primary_length,
                              name, request->name_length)) {
        state->overlay.primary_present = 0;
    } else {
        state->overlay.link_present = 0;
    }
    if (!state->overlay.primary_present && !state->overlay.link_present) {
        state->nodes[FSD_OVERLAY_NODE].active = 0;
    }
    if (fsd_journal_commit(state) < 0) return NEVA_STATUS_IO;
    state->directory_generation++;
    fsd_epoch_bump_ns(state);
    return NEVA_STATUS_OK;
}

int fsd_valid_file_metadata(const NevaServiceInvocation* call,
                            const NevaFileMetadataV1** meta_out) {
    if (call->payload_length != sizeof(NevaFileMetadataV1)) return 0;
    const NevaFileMetadataV1* meta =
        (const NevaFileMetadataV1*)(uintptr_t)call->arg0;
    if (meta->magic != NEVA_FILE_METADATA_MAGIC
        || meta->version != NEVA_FILESYSTEM_ABI_VERSION
        || meta->size != sizeof(*meta)
        || meta->fields == 0
        || (meta->fields & ~NEVA_METADATA_FIELDS_MASK) != 0) {
        return 0;
    }
    if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
        if ((meta->mode & ~0777U) != 0) return 0;
    } else if (meta->mode != 0) {
        return 0;
    }
    if ((meta->fields & NEVA_METADATA_FIELD_MTIME) == 0 && meta->mtime_sec != 0) {
        return 0;
    }
    if ((meta->fields & NEVA_METADATA_FIELD_UID) != 0) {
        if (meta->owner_uid > UINT16_MAX) return 0;
    } else if (meta->owner_uid != 0) {
        return 0;
    }
    if ((meta->fields & NEVA_METADATA_FIELD_GID) != 0) {
        if (meta->owner_gid > UINT16_MAX) return 0;
    } else if (meta->owner_gid != 0) {
        return 0;
    }
    *meta_out = meta;
    return 1;
}

NevaStatus fsd_apply_nevfs_metadata(FsdState* state, uint32_t ino, uint32_t gen,
                                    const NevfsInode* inode,
                                    const NevaServiceInvocation* call,
                                    const NevaFileMetadataV1* meta) {
    if (call->caller_euid != 0) {
        if (inode->uid != call->caller_euid) return NEVA_STATUS_ACCESS_DENIED;
        if ((meta->fields & NEVA_METADATA_FIELD_UID) != 0
            && meta->owner_uid != inode->uid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_GID) != 0
            && meta->owner_gid != inode->gid
            && meta->owner_gid != call->caller_egid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
    }
    int rc = nevfs_set_metadata(
        &state->nevfs, ino, gen, (uint32_t)meta->expected_change_generation,
        (meta->fields & NEVA_METADATA_FIELD_MODE) != 0, meta->mode,
        (meta->fields & NEVA_METADATA_FIELD_UID) != 0, meta->owner_uid,
        (meta->fields & NEVA_METADATA_FIELD_GID) != 0, meta->owner_gid,
        (meta->fields & NEVA_METADATA_FIELD_MTIME) != 0, meta->mtime_sec);
    return fsd_nevfs_status(rc);
}

static NevaStatus tree_rename(FsdState* state, uint32_t parent,
                              uint32_t dst_parent,
                              const NevaFsRenameV1* request,
                              const uint8_t* source,
                              const uint8_t* target) {
    FsdTree* tree = &state->tree;
    if (tree->failed) return NEVA_STATUS_IO;
    if (request->source_generation != state->directory_generation
        || (dst_parent != parent
            && request->target_generation != state->directory_generation)) {
        return NEVA_STATUS_STALE;
    }
    int src_child = fsd_find_child(state, parent, source, request->source_name_length);
    if (src_child < 0) return NEVA_STATUS_NOT_FOUND;
    if ((uint32_t)src_child < FSD_TREE_NODE_BASE) return NEVA_STATUS_ACCESS_DENIED;
    int dst_child = fsd_find_child(state, dst_parent, target, request->target_name_length);
    if (dst_child == src_child) return NEVA_STATUS_OK;
    tree->next = tree->current;
    if (dst_child >= 0) {
        if ((uint32_t)dst_child < FSD_TREE_NODE_BASE) return NEVA_STATUS_ACCESS_DENIED;
        if (state->nodes[src_child].kind != state->nodes[dst_child].kind) {
            return NEVA_STATUS_BAD_STATE;
        }
        if (state->nodes[dst_child].kind == NEVA_FS_KIND_DIRECTORY) {
            for (uint32_t i = 1; i < FSD_NODE_MAX; i++) {
                if (state->nodes[i].active && state->nodes[i].parent == (uint32_t)dst_child) {
                    return NEVA_STATUS_BUSY;
                }
            }
        }
        tree->next.nodes[(uint32_t)dst_child - FSD_TREE_NODE_BASE].kind = 0;
    }
    if (state->nodes[src_child].kind == NEVA_FS_KIND_DIRECTORY) {
        uint32_t walk = dst_parent;
        while (walk >= FSD_TREE_NODE_BASE) {
            if (walk == (uint32_t)src_child) return NEVA_STATUS_INVALID_ARGUMENT;
            walk = state->nodes[walk].parent;
        }
    }
    FsdTreeNode* moved = &tree->next.nodes[(uint32_t)src_child - FSD_TREE_NODE_BASE];
    moved->parent = (uint16_t)dst_parent;
    memset(moved->name, 0, sizeof(moved->name));
    memcpy(moved->name, target, request->target_name_length);
    if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
    fsd_tree_publish(state);
    state->directory_generation++;
    fsd_epoch_bump_ns(state);
    fsd_epoch_bump_dac(state);
    return NEVA_STATUS_OK;
}

static NevaStatus mutate_rename_link(FsdState* state, uint32_t port,
                                     uint32_t parent,
                                     const NevaServiceInvocation* call) {
    uint32_t dst_parent = parent;
    if (call->handle != NEVA_INVALID_HANDLE) {
        NevaRemoteObjectInfoV2 remote = { 0 };
        NevaStatus q = (NevaStatus)(int64_t)sys_rpc5(
            port, SERVICE_PORT_RPC_VERIFY_REMOTE,
            call->handle, (uint64_t)(uintptr_t)&remote, sizeof(remote));
        (void)sys_handle_close(call->handle);
        if (q != NEVA_STATUS_OK
            || remote.magic != NEVA_REMOTE_INFO_MAGIC
            || remote.version != NEVA_SERVICE_ABI_VERSION
            || remote.size != sizeof(remote)
            || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY
            || remote.interface_id != NEVA_DIRECTORY_INTERFACE_ID
            || (remote.rights & (1U << (DIRECTORY_RPC_RENAME - 1U))) == 0) {
            return NEVA_STATUS_BAD_HANDLE;
        }
        int dst = fsd_directory_node(state, remote.object_id);
        if (dst < 0) return NEVA_STATUS_STALE;
        dst_parent = (uint32_t)dst;
    }
    if (call->payload_length < sizeof(NevaFsRenameV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsRenameV1* request = (NevaFsRenameV1*)(uintptr_t)call->arg0;
    if (request->magic != NEVA_RENAME_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->source_name_length == 0
        || request->source_name_length > NEVA_FS_COMPONENT_MAX
        || request->target_name_length == 0
        || request->target_name_length > NEVA_FS_COMPONENT_MAX
        || request->source_name_offset != sizeof(*request)
        || request->target_name_offset
               != sizeof(*request) + request->source_name_length
        || call->payload_length != request->target_name_offset
               + request->target_name_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t* source = (uint8_t*)request + request->source_name_offset;
    uint8_t* target = (uint8_t*)request + request->target_name_offset;
    for (uint16_t i = 0; i < request->source_name_length; i++) {
        if (source[i] < 0x20U || source[i] > 0x7EU
            || source[i] == '/' || source[i] == '\\') {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    for (uint16_t i = 0; i < request->target_name_length; i++) {
        if (target[i] < 0x20U || target[i] > 0x7EU
            || target[i] == '/' || target[i] == '\\') {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    }
    if ((request->source_name_length == 1 && source[0] == '.')
        || (request->source_name_length == 2 && source[0] == '.' && source[1] == '.')
        || (request->target_name_length == 1 && target[0] == '.')
        || (request->target_name_length == 2 && target[0] == '.' && target[1] == '.')) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->method == DIRECTORY_RPC_RENAME && state->tree.enabled) {
        int src_child = fsd_find_child(state, parent, source, request->source_name_length);
        if (src_child != FSD_OVERLAY_NODE) {
            if (request->source_name_length > 31 || request->target_name_length > 31) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            return tree_rename(state, parent, dst_parent, request, source, target);
        }
    }
    if (dst_parent != parent) return NEVA_STATUS_NOT_SUPPORTED;
    if (!fsd_overlay_lookup(state, parent, source, request->source_name_length)) {
        return NEVA_STATUS_NOT_FOUND;
    }
    if (fsd_find_child(state, parent, target, request->target_name_length) >= 0) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    if (call->method == DIRECTORY_RPC_RENAME) {
        char* stored = state->overlay.primary;
        uint8_t* length = &state->overlay.primary_length;
        if (state->overlay.link_present
            && fsd_overlay_name_equal(state->overlay.link,
                                  state->overlay.link_length, source,
                                  request->source_name_length)) {
            stored = state->overlay.link;
            length = &state->overlay.link_length;
        }
        memset(stored, 0, 32);
        memcpy(stored, target, request->target_name_length);
        *length = (uint8_t)request->target_name_length;
    } else {
        if (state->overlay.link_present) return NEVA_STATUS_NO_MEMORY;
        state->overlay.link_present = 1;
        state->overlay.link_length = (uint8_t)request->target_name_length;
        memcpy(state->overlay.link, target, request->target_name_length);
    }
    if (fsd_journal_commit(state) < 0) return NEVA_STATUS_IO;
    state->directory_generation++;
    fsd_epoch_bump_ns(state);
    if (call->method == DIRECTORY_RPC_RENAME) fsd_epoch_bump_dac(state);
    return NEVA_STATUS_OK;
}

typedef struct {
    NevaDirectoryEnumerateV1* request;
    uint8_t* output;
    uint32_t count;
    uint32_t name_cursor;
} NevfsEnumCtx;

static int nevfs_enum_collect(void* ctx_ptr, uint32_t inode_num, uint8_t kind,
                              uint32_t mode, uint32_t size, uint32_t generation,
                              const uint8_t* name, uint8_t name_len,
                              uint64_t next_cookie) {
    (void)mode;
    NevfsEnumCtx* ctx = ctx_ptr;
    if (ctx->count >= ctx->request->entry_capacity
        || ctx->name_cursor + name_len > ctx->request->data_length) {
        return 1;
    }
    NevaDirectoryEntryV1* entry = &((NevaDirectoryEntryV1*)ctx->output)[ctx->count++];
    uint8_t fs_kind = kind == NEVFS_KIND_DIRECTORY ? NEVA_FS_KIND_DIRECTORY
        : kind == NEVFS_KIND_SYMLINK ? NEVA_FS_KIND_SYMLINK
        : NEVA_FS_KIND_FILE;
    *entry = (NevaDirectoryEntryV1){
        .object_id = fsd_nevfs_object_id(
            fs_kind == NEVA_FS_KIND_DIRECTORY ? FSD_NEVFS_DIR_TAG : FSD_NEVFS_FILE_TAG,
            inode_num, generation),
        .object_generation = generation,
        .kind = fs_kind,
        .name_length = name_len,
        .name_offset = ctx->request->data_offset + ctx->name_cursor,
        .rights = fs_kind == NEVA_FS_KIND_DIRECTORY
            ? HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
            : HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
        .byte_size = size,
        .cookie = next_cookie,
    };
    memcpy(ctx->output + ctx->name_cursor, name, name_len);
    ctx->name_cursor += name_len;
    return 0;
}

typedef struct {
    FsdState* state;
    uint32_t port;
} NevfsRemoveDeferCtx;

static int nevfs_remove_defer_cb(void* ctx_ptr, uint32_t ino, uint32_t gen) {
    NevfsRemoveDeferCtx* ctx = (NevfsRemoveDeferCtx*)ctx_ptr;
    if (ctx->state->orphan_count >= FSD_ORPHAN_MAX) return 0;
    static const uint64_t cap_variants[2] = { 0ULL, FSD_DIR_CAP_WRITE };
    for (uint32_t i = 0U; i < 2U; i++) {
        uint64_t f_oid = fsd_nevfs_object_id_caps(
            FSD_NEVFS_FILE_TAG, ino, gen, cap_variants[i]);
        int64_t f_refs = (int64_t)sys_rpc(
            ctx->port, SERVICE_PORT_RPC_COUNT_REMOTE,
            f_oid, NEVA_OBJECT_TYPE_REMOTE_FILE);
        if (f_refs > 0) return 1;
    }
    if (fsd_pager_bloom_test(ctx->state, ino)) {
        for (uint32_t i = 0U; i < 2U; i++) {
            uint64_t p_oid = fsd_nevfs_object_id_caps(
                FSD_NEVFS_PAGER_TAG, ino, gen, cap_variants[i]);
            int64_t p_refs = (int64_t)sys_rpc(
                ctx->port, SERVICE_PORT_RPC_COUNT_REMOTE,
                p_oid, NEVA_OBJECT_TYPE_PAGER_FILE);
            if (p_refs > 0) return 1;
        }
    }
    return 0;
}

static uint8_t nevfs_inode_fs_kind(const NevfsInode* inode) {
    uint16_t fmt = inode->mode & NEVFS_S_IFMT;
    if (fmt == NEVFS_S_IFDIR) return NEVA_FS_KIND_DIRECTORY;
    if (fmt == NEVFS_S_IFLNK) return NEVA_FS_KIND_SYMLINK;
    return NEVA_FS_KIND_FILE;
}

static NevaStatus nevfs_serve_directory(FsdState* state, uint32_t port,
                                        const NevaServiceInvocation* call,
                                        uint32_t* reply_handle) {
    uint32_t dir_ino = 0, dir_gen = 0;
    uint64_t dir_caps = 0;
    if (fsd_nevfs_decode_id_caps(call->object_id, FSD_NEVFS_DIR_TAG,
                                 &dir_ino, &dir_gen, &dir_caps) < 0) {
        return NEVA_STATUS_STALE;
    }
    fsd_lock(state);
    NevfsInode dir_inode;
    int vrc = nevfs_validate_inode(&state->nevfs, dir_ino, dir_gen,
                                   NEVFS_KIND_DIRECTORY, &dir_inode);
    if (vrc != NEVFS_OK) {
        fsd_unlock(state);
        return fsd_nevfs_status(vrc);
    }

    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        uint32_t max_rights = fsd_dir_allowed_rights(dir_caps)
            & (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
               | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA
               | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE
               | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_WRITE_DATA
               | HANDLE_RIGHT_METADATA_WRITE);
        NevaDirectoryInfoV1* info = (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = fsd_nevfs_object_id(
                FSD_NEVFS_DIR_TAG, dir_ino, dir_inode.generation),
            .object_generation = dir_inode.generation,
            .directory_generation = dir_inode.change_gen,
            .rights = max_rights,
            .flags = NEVA_DIRECTORY_INFO_FLAG_HAS_MODE
                | NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER,
            .mode = dir_inode.mode & 0777U,
            .uid = dir_inode.uid,
            .gid = dir_inode.gid,
            .mtime_sec = dir_inode.mtime,
            .ctime_sec = dir_inode.ctime,
        };
        fsd_unlock(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_SET_METADATA) {
        if ((dir_caps & (FSD_DIR_CAP_WRITE | FSD_DIR_CAP_ADMIN)) == 0) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        const NevaFileMetadataV1* meta = NULL;
        if (!fsd_valid_file_metadata(call, &meta)) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus status = fsd_apply_nevfs_metadata(state, dir_ino, dir_gen,
                                                     &dir_inode, call, meta);
        if (status == NEVA_STATUS_OK) fsd_epoch_bump_dac(state);
        fsd_unlock(state);
        return status;
    }
    if (call->method == DIRECTORY_RPC_ENUMERATE) {
        if (!fsd_posix_access_ok(call->caller_euid, call->caller_egid,
                                 dir_inode.uid, dir_inode.gid,
                                 dir_inode.mode, 4U, 1)) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (call->payload_length != sizeof(NevaDirectoryEnumerateV1) || !call->handle) {
            fsd_unlock(state);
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
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t data_offset = request->data_offset;
        uint32_t data_length = request->data_length;
        fsd_unlock(state);

        NevaStatus shm_status = fsd_shm_validate(
            call->handle, data_offset, data_length, 1);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;

        fsd_lock(state);
        NevfsEnumCtx ectx = {
            .request = request,
            .output = mapping + data_offset,
            .count = 0,
            .name_cursor = request->entry_capacity * sizeof(NevaDirectoryEntryV1),
        };
        uint64_t start_cookie = (request->flags & NEVA_ENUM_FLAG_RESTART)
            ? 0 : request->cookie;
        uint64_t next_cookie = 0;
        int rc = nevfs_dir_enumerate(&state->nevfs, dir_ino, dir_gen,
                                     start_cookie, nevfs_enum_collect, &ectx,
                                     &next_cookie);
        request->entry_count = (uint16_t)ectx.count;
        request->cookie = next_cookie;
        fsd_unlock(state);

        if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
        return fsd_nevfs_status(rc);
    }
    if (call->method == DIRECTORY_RPC_CREATE || call->method == DIRECTORY_RPC_REMOVE) {
        if ((dir_caps & (FSD_DIR_CAP_WRITE | FSD_DIR_CAP_ADMIN)) == 0) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!fsd_posix_access_ok(call->caller_euid, call->caller_egid,
                                 dir_inode.uid, dir_inode.gid,
                                 dir_inode.mode, 3U, 1)) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        NevaFsMutationV1* request;
        uint8_t* name;
        if (!valid_mutation(call, &request, &name)) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (request->expected_directory_generation != 0
            && request->expected_directory_generation != dir_inode.change_gen) {
            fsd_unlock(state);
            return NEVA_STATUS_STALE;
        }
        fsd_reap_orphans(state, port, 0);
        if (call->method == DIRECTORY_RPC_CREATE) {
            if (request->kind != NEVA_FS_KIND_FILE
                && request->kind != NEVA_FS_KIND_DIRECTORY
                && request->kind != NEVA_FS_KIND_SYMLINK) {
                fsd_unlock(state);
                return NEVA_STATUS_NOT_SUPPORTED;
            }
            uint32_t allowed = fsd_dir_allowed_rights(
                dir_caps & ~FSD_DIR_CAP_ADMIN);
            if ((request->requested_rights & ~allowed) != 0) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            uint16_t owner_uid = call->caller_euid;
            uint16_t owner_gid = call->caller_egid;
            if ((request->flags & NEVA_MUTATION_FLAG_SET_OWNER) != 0) {
                if (call->caller_euid != 0U
                    && (request->owner_uid != call->caller_euid
                        || request->owner_gid != call->caller_egid)) {
                    fsd_unlock(state);
                    return NEVA_STATUS_ACCESS_DENIED;
                }
                owner_uid = request->owner_uid;
                owner_gid = request->owner_gid;
            }
            uint32_t new_ino = 0;
            NevfsInode new_inode;
            uint16_t kind = request->kind == NEVA_FS_KIND_DIRECTORY
                ? NEVFS_KIND_DIRECTORY
                : request->kind == NEVA_FS_KIND_SYMLINK
                    ? NEVFS_KIND_SYMLINK : NEVFS_KIND_FILE;
            int rc = nevfs_dir_create_owned(
                &state->nevfs, dir_ino, dir_gen, name, request->name_length,
                kind, request->mode & 0777U, owner_uid, owner_gid,
                &new_ino, &new_inode);
            if (rc == NEVFS_ERR_NOSPC && state->orphan_count > 0U) {
                fsd_reap_orphans(state, port, 1);
                rc = nevfs_dir_create_owned(
                    &state->nevfs, dir_ino, dir_gen, name, request->name_length,
                    kind, request->mode & 0777U, owner_uid, owner_gid,
                    &new_ino, &new_inode);
            }
            if (rc != NEVFS_OK) {
                fsd_unlock(state);
                return fsd_nevfs_status(rc);
            }
            fsd_epoch_bump_ns(state);
            uint64_t child_caps = fsd_dir_caps_from_rights(request->requested_rights)
                & dir_caps & ~FSD_DIR_CAP_ADMIN;
            *reply_handle = fsd_mint_nevfs_inode_caps(
                state, port, new_ino, &new_inode,
                request->requested_rights, child_caps);
            fsd_unlock(state);
            return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
        }
        uint16_t expected_kind = request->kind == NEVA_FS_KIND_DIRECTORY
            ? NEVFS_KIND_DIRECTORY
            : request->kind == NEVA_FS_KIND_SYMLINK
                ? NEVFS_KIND_SYMLINK : NEVFS_KIND_FILE;
        NevfsRemoveDeferCtx defer_ctx = { .state = state, .port = port };
        NevfsCheckOpenCb defer_fn =
            (expected_kind != NEVFS_KIND_DIRECTORY
             && state->orphan_count < FSD_ORPHAN_MAX)
                ? nevfs_remove_defer_cb : NULL;
        uint32_t freed_ino = 0;
        uint32_t orphan_ino = 0;
        uint32_t orphan_gen = 0;
        int rc = nevfs_dir_remove_cb(&state->nevfs, dir_ino, dir_gen,
                                     name, request->name_length, expected_kind,
                                     defer_fn, &defer_ctx,
                                     &orphan_ino, &orphan_gen, &freed_ino);
        if (rc == NEVFS_OK) {
            if (orphan_ino != 0 && state->orphan_count < FSD_ORPHAN_MAX) {
                state->orphans[state->orphan_count++] = (FsdOrphan){
                    .ino = orphan_ino,
                    .gen = orphan_gen,
                };
            }
            if (freed_ino != 0) {
                fsd_pager_invalidate_inode(state, freed_ino);
                fsd_file_locks_clear_inode(state, freed_ino);
            }
            fsd_epoch_bump_ns(state);
            if (expected_kind == NEVFS_KIND_DIRECTORY) {
                fsd_epoch_bump_dac(state);
            }
        }
        fsd_unlock(state);
        return fsd_nevfs_status(rc);
    }
    if (call->method == DIRECTORY_RPC_RENAME || call->method == DIRECTORY_RPC_LINK) {
        if (call->method == DIRECTORY_RPC_RENAME) {
            if ((dir_caps & (FSD_DIR_CAP_WRITE | FSD_DIR_CAP_ADMIN)) == 0) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            if (!fsd_posix_access_ok(call->caller_euid, call->caller_egid,
                                     dir_inode.uid, dir_inode.gid,
                                     dir_inode.mode, 3U, 1)) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
        } else {
            if (!fsd_posix_access_ok(call->caller_euid, call->caller_egid,
                                     dir_inode.uid, dir_inode.gid,
                                     dir_inode.mode, 1U, 1)) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
        }
        uint32_t dst_ino = dir_ino;
        uint32_t dst_gen = dir_gen;
        uint64_t dst_caps = dir_caps;
        NevfsInode dst_inode = dir_inode;
        if (call->handle != NEVA_INVALID_HANDLE) {
            NevaRemoteObjectInfoV2 remote = { 0 };
            NevaStatus q = (NevaStatus)(int64_t)sys_rpc5(
                port, SERVICE_PORT_RPC_VERIFY_REMOTE,
                call->handle, (uint64_t)(uintptr_t)&remote, sizeof(remote));
            (void)sys_handle_close(call->handle);
            uint32_t req_right = call->method == DIRECTORY_RPC_RENAME
                ? (1U << (DIRECTORY_RPC_RENAME - 1U))
                : (1U << (DIRECTORY_RPC_CREATE - 1U));
            int valid_remote = q == NEVA_STATUS_OK
                && remote.magic == NEVA_REMOTE_INFO_MAGIC
                && remote.version == NEVA_SERVICE_ABI_VERSION
                && remote.size == sizeof(remote)
                && remote.object_type == NEVA_OBJECT_TYPE_DIRECTORY
                && remote.interface_id == NEVA_DIRECTORY_INTERFACE_ID
                && (remote.rights & req_right) != 0;
            if (!valid_remote) {
                fsd_unlock(state);
                return NEVA_STATUS_BAD_HANDLE;
            }
            if (fsd_nevfs_decode_id_caps(remote.object_id, FSD_NEVFS_DIR_TAG,
                                         &dst_ino, &dst_gen, &dst_caps) < 0) {
                fsd_unlock(state);
                return NEVA_STATUS_STALE;
            }
            if ((dst_caps & FSD_DIR_CAP_ADMIN) != 0) {
                fsd_unlock(state);
                return NEVA_STATUS_BAD_HANDLE;
            }
            int drc = nevfs_validate_inode(&state->nevfs, dst_ino, dst_gen,
                                           NEVFS_KIND_DIRECTORY, &dst_inode);
            if (drc != NEVFS_OK) {
                fsd_unlock(state);
                return fsd_nevfs_status(drc);
            }
        }
        if ((dst_caps & (FSD_DIR_CAP_WRITE | FSD_DIR_CAP_ADMIN)) == 0) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!fsd_posix_access_ok(call->caller_euid, call->caller_egid,
                                 dst_inode.uid, dst_inode.gid,
                                 dst_inode.mode, 3U, 1)) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (call->payload_length < sizeof(NevaFsRenameV1)) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaFsRenameV1* request = (NevaFsRenameV1*)(uintptr_t)call->arg0;
        if (request->magic != NEVA_RENAME_MAGIC
            || request->version != NEVA_FILESYSTEM_ABI_VERSION
            || request->size != sizeof(*request)
            || request->source_name_length == 0
            || request->source_name_length > NEVA_FS_COMPONENT_MAX
            || request->target_name_length == 0
            || request->target_name_length > NEVA_FS_COMPONENT_MAX
            || request->source_name_offset != sizeof(*request)
            || request->target_name_offset != sizeof(*request) + request->source_name_length
            || call->payload_length != request->target_name_offset + request->target_name_length) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if ((request->source_generation != 0
             && request->source_generation != dir_inode.change_gen)
            || (request->target_generation != 0
                && request->target_generation != dst_inode.change_gen)) {
            fsd_unlock(state);
            return NEVA_STATUS_STALE;
        }
        uint8_t* source = (uint8_t*)request + request->source_name_offset;
        uint8_t* target = (uint8_t*)request + request->target_name_offset;
        if (!fsd_valid_component_name(source, request->source_name_length)
            || !fsd_valid_component_name(target, request->target_name_length)) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        fsd_reap_orphans(state, port, 0);
        if (call->method == DIRECTORY_RPC_RENAME) {
            uint32_t freed_ino = 0;
            int rc = nevfs_dir_rename(&state->nevfs, dir_ino, dir_gen,
                                      source, request->source_name_length,
                                      dst_ino, dst_gen,
                                      target, request->target_name_length,
                                      &freed_ino);
            if (rc == NEVFS_OK) {
                if (freed_ino != 0) {
                    fsd_pager_invalidate_inode(state, freed_ino);
                    fsd_file_locks_clear_inode(state, freed_ino);
                }
                fsd_epoch_bump_ns(state);
                fsd_epoch_bump_dac(state);
            }
            fsd_unlock(state);
            return fsd_nevfs_status(rc);
        }
        int rc = nevfs_dir_link(&state->nevfs, dir_ino, dir_gen,
                                source, request->source_name_length,
                                dst_ino, dst_gen,
                                target, request->target_name_length);
        if (rc == NEVFS_OK) fsd_epoch_bump_ns(state);
        fsd_unlock(state);
        return fsd_nevfs_status(rc);
    }
    if (call->method == DIRECTORY_RPC_SYMLINK) {
        if ((dir_caps & (FSD_DIR_CAP_WRITE | FSD_DIR_CAP_ADMIN)) == 0) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!fsd_posix_access_ok(call->caller_euid, call->caller_egid,
                                 dir_inode.uid, dir_inode.gid,
                                 dir_inode.mode, 3U, 1)) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        NevaFsMutationV1* request = NULL;
        uint8_t* name = NULL;
        uint8_t* target = NULL;
        uint16_t target_len = 0U;
        if (!valid_symlink_mutation(call, &request, &name, &target, &target_len)) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (request->expected_directory_generation != 0
            && request->expected_directory_generation != dir_inode.change_gen) {
            fsd_unlock(state);
            return NEVA_STATUS_STALE;
        }
        uint32_t allowed = fsd_dir_allowed_rights(dir_caps & ~FSD_DIR_CAP_ADMIN);
        if ((request->requested_rights & ~allowed) != 0) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint16_t owner_uid = call->caller_euid;
        uint16_t owner_gid = call->caller_egid;
        if ((request->flags & NEVA_MUTATION_FLAG_SET_OWNER) != 0) {
            if (call->caller_euid != 0U
                && (request->owner_uid != call->caller_euid
                    || request->owner_gid != call->caller_egid)) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            owner_uid = request->owner_uid;
            owner_gid = request->owner_gid;
        }
        fsd_reap_orphans(state, port, 0);
        uint32_t sym_mode = request->mode ? (request->mode & 0777U) : 0777U;
        uint32_t new_ino = 0U;
        NevfsInode new_inode;
        int rc = nevfs_dir_symlink_owned(
            &state->nevfs, dir_ino, dir_gen, name, request->name_length,
            target, target_len, sym_mode, owner_uid, owner_gid,
            &new_ino, &new_inode);
        if (rc == NEVFS_ERR_NOSPC && state->orphan_count > 0U) {
            fsd_reap_orphans(state, port, 1);
            rc = nevfs_dir_symlink_owned(
                &state->nevfs, dir_ino, dir_gen, name, request->name_length,
                target, target_len, sym_mode, owner_uid, owner_gid,
                &new_ino, &new_inode);
        }
        if (rc != NEVFS_OK) {
            fsd_unlock(state);
            return fsd_nevfs_status(rc);
        }
        fsd_epoch_bump_ns(state);
        if (request->requested_rights != 0U) {
            *reply_handle = fsd_mint_nevfs_inode_caps(
                state, port, new_ino, &new_inode,
                request->requested_rights, 0ULL);
            fsd_unlock(state);
            return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
        }
        fsd_unlock(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_SYNC) {
        if (call->payload_length != 0) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        fsd_reap_orphans(state, port, 1);
        fsd_unlock(state);
        return fsd_nevfs_status(fsd_nevfs_sync_unlocked(state));
    }
    if (call->method != DIRECTORY_RPC_LOOKUP) {
        fsd_unlock(state);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->payload_length < sizeof(NevaFsResolveV1)) {
        fsd_unlock(state);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
    int admin_root = (dir_caps & FSD_DIR_CAP_ADMIN) != 0
        && call->caller_euid == 0U;
    int batch_lookup = admin_root
        && request->reserved[1] == FSD_BATCH_LOOKUP_MAGIC;
    uint16_t max_path = batch_lookup ? NEVA_FS_PATH_MAX : NEVA_FS_COMPONENT_MAX;
    if (request->magic != NEVA_RESOLVE_MAGIC
        || request->version != NEVA_FILESYSTEM_ABI_VERSION
        || request->size != sizeof(*request)
        || request->path_offset != sizeof(*request)
        || request->path_length == 0
        || request->path_length > max_path
        || call->payload_length != sizeof(*request) + request->path_length) {
        fsd_unlock(state);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint16_t eff_euid = call->caller_euid;
    uint16_t eff_egid = call->caller_egid;
    int delegated = 0;
    if (admin_root
        && (request->reserved[0] >> 32) == FSD_DELEGATED_CRED_MAGIC) {
        eff_euid = (uint16_t)((request->reserved[0] >> 16) & 0xFFFFU);
        eff_egid = (uint16_t)(request->reserved[0] & 0xFFFFU);
        delegated = 1;
    }
    if (batch_lookup) {
        uint32_t client_rights = request->requested_rights & ~HANDLE_RIGHT_MOUNT_ADMIN;
        uint32_t allowed = fsd_dir_allowed_rights(dir_caps & ~FSD_DIR_CAP_ADMIN);
        if (client_rights == 0U || (client_rights & ~allowed) != 0) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        const uint8_t* path = (const uint8_t*)request + request->path_offset;
        uint16_t cursor = 0;
        uint32_t cur_ino = dir_ino;
        NevfsInode cur_inode = dir_inode;
        int world_traversable = ((dir_inode.mode & 0111U) == 0111U);
        uint32_t comp_seen = 0;
        uint32_t child_ino = 0;
        NevfsInode child_inode;
        while (cursor < request->path_length) {
            if (comp_seen >= 32U) {
                fsd_unlock(state);
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            uint16_t start = cursor;
            while (cursor < request->path_length && path[cursor] != '/') cursor++;
            uint16_t clen = cursor - start;
            if (!fsd_valid_component_name(path + start, clen)) {
                fsd_unlock(state);
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            int is_final = (cursor == request->path_length);
            if (!is_final) cursor++; // skip '/'
            if (!is_final && cursor == request->path_length) {
                fsd_unlock(state);
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            if ((cur_inode.mode & 0111U) != 0111U) world_traversable = 0;
            if (!fsd_posix_access_ok(eff_euid, eff_egid, cur_inode.uid,
                                     cur_inode.gid, cur_inode.mode, 1U, 1)) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            int lrc = nevfs_dir_lookup_inode(&state->nevfs, cur_ino, &cur_inode,
                                             path + start, clen,
                                             &child_ino, &child_inode);
            if (lrc != NEVFS_OK) {
                if (lrc == NEVFS_ERR_NOENT) {
                    request->reserved0 = world_traversable ? 1U : 0U;
                }
                fsd_unlock(state);
                return fsd_nevfs_status(lrc);
            }
            comp_seen++;
            if (!is_final) {
                uint16_t cfmt = child_inode.mode & NEVFS_S_IFMT;
                if (cfmt == NEVFS_S_IFLNK) {
                    // Signal vfsd to fall back to component-by-component walk
                    // so symlink expansion runs without negative caching.
                    request->reserved0 = FSD_BATCH_HIT_SYMLINK;
                    fsd_unlock(state);
                    return NEVA_STATUS_NOT_FOUND;
                }
                if (cfmt != NEVFS_S_IFDIR) {
                    request->reserved0 = 0U;
                    fsd_unlock(state);
                    return NEVA_STATUS_NOT_FOUND;
                }
                cur_ino = child_ino;
                cur_inode = child_inode;
            }
        }
        if (comp_seen == 0) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        int child_is_dir = (child_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR;
        int child_is_lnk = (child_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK;
        int follow_lnk = child_is_lnk
            && (request->resolve_flags & NEVA_RESOLVE_FLAG_NOFOLLOW) == 0;
        if ((request->resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
            && !child_is_dir && !follow_lnk) {
            request->reserved0 = 0U;
            fsd_unlock(state);
            return NEVA_STATUS_NOT_FOUND;
        }
        uint32_t mint_rights = client_rights;
        uint64_t child_caps = fsd_dir_caps_from_rights(client_rights)
            & dir_caps & ~FSD_DIR_CAP_ADMIN;
        if (follow_lnk) {
            // Returning a symlink handle to vfsd so it can READLINK and
            // re-resolve the target with full DAC/rights enforcement.
            mint_rights = HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA;
            child_caps = 0ULL;
        } else {
            if (!fsd_check_inode_dac(eff_euid, eff_egid, &child_inode,
                                     client_rights)) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            if (!child_is_dir
                && fsd_nevfs_file_method_mask(&child_inode, client_rights) == 0) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
            if (child_is_dir
                && fsd_directory_method_mask(state, client_rights) == 0) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
        }
        *reply_handle = fsd_mint_nevfs_inode_caps(
            state, port, child_ino, &child_inode, mint_rights, child_caps);
        if (!*reply_handle) {
            fsd_unlock(state);
            return NEVA_STATUS_NO_MEMORY;
        }
        fsd_resolve_write_meta(
            request, nevfs_inode_fs_kind(&child_inode),
            child_inode.mode & 0777U, (uint16_t)child_inode.uid,
            (uint16_t)child_inode.gid, child_inode.change_gen,
            child_is_dir ? 0ULL : (uint64_t)child_inode.size);
        fsd_unlock(state);
        return NEVA_STATUS_OK;
    }
    if (!fsd_posix_access_ok(eff_euid, eff_egid, dir_inode.uid, dir_inode.gid,
                             dir_inode.mode, 1U, 1)) {
        fsd_unlock(state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    uint32_t allowed = fsd_dir_allowed_rights(dir_caps);
    if ((request->requested_rights & ~allowed) != 0) {
        fsd_unlock(state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    uint32_t child_ino = 0;
    NevfsInode child_inode;
    int rc = nevfs_dir_lookup_inode(&state->nevfs, dir_ino, &dir_inode,
                                    (uint8_t*)request + request->path_offset,
                                    request->path_length, &child_ino, &child_inode);
    if (rc != NEVFS_OK) {
        if (rc == NEVFS_ERR_NOENT && admin_root) {
            request->reserved0 = ((dir_inode.mode & 0111U) == 0111U) ? 1U : 0U;
        }
        fsd_unlock(state);
        return fsd_nevfs_status(rc);
    }
    int child_is_dir = (child_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFDIR;
    int child_is_lnk = (child_inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK;
    int follow_lnk = child_is_lnk
        && (request->resolve_flags & NEVA_RESOLVE_FLAG_NOFOLLOW) == 0;
    if ((request->resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
        && !child_is_dir && !(follow_lnk && admin_root)) {
        request->reserved0 = 0U;
        fsd_unlock(state);
        return NEVA_STATUS_NOT_FOUND;
    }
    int internal_walk = (dir_caps & FSD_DIR_CAP_ADMIN) != 0
        && (request->requested_rights & HANDLE_RIGHT_MOUNT_ADMIN) != 0;
    uint32_t mint_rights = request->requested_rights;
    uint64_t child_caps = fsd_dir_caps_from_rights(request->requested_rights)
        & dir_caps;
    if (internal_walk) {
        if (child_is_lnk) {
            mint_rights = HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA;
            child_caps = 0ULL;
        } else {
            if (!child_is_dir) {
                request->reserved0 = 0U;
                fsd_unlock(state);
                return NEVA_STATUS_NOT_FOUND;
            }
            if (delegated && !fsd_posix_access_ok(eff_euid, eff_egid,
                                                  child_inode.uid,
                                                  child_inode.gid,
                                                  child_inode.mode, 1U, 1)) {
                fsd_unlock(state);
                return NEVA_STATUS_ACCESS_DENIED;
            }
        }
    } else if (follow_lnk && admin_root) {
        mint_rights = HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA;
        child_caps = 0ULL;
    } else {
        if (!fsd_check_inode_dac(eff_euid, eff_egid, &child_inode,
                                 request->requested_rights)) {
            fsd_unlock(state);
            return NEVA_STATUS_ACCESS_DENIED;
        }
    }
    if (!child_is_dir
        && fsd_nevfs_file_method_mask(&child_inode, mint_rights) == 0) {
        fsd_unlock(state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (child_is_dir
        && fsd_directory_method_mask(state, mint_rights) == 0) {
        fsd_unlock(state);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    *reply_handle = fsd_mint_nevfs_inode_caps(
        state, port, child_ino, &child_inode, mint_rights, child_caps);
    if (!*reply_handle) {
        fsd_unlock(state);
        return NEVA_STATUS_NO_MEMORY;
    }
    fsd_resolve_write_meta(
        request, nevfs_inode_fs_kind(&child_inode),
        child_inode.mode & 0777U, (uint16_t)child_inode.uid,
        (uint16_t)child_inode.gid, child_inode.change_gen,
        child_is_dir ? 0ULL : (uint64_t)child_inode.size);
    fsd_unlock(state);
    return NEVA_STATUS_OK;
}

NevaStatus fsd_serve_directory(FsdState* state, uint32_t port,
                               const NevaServiceInvocation* call,
                               uint32_t* reply_handle) {
    if (state->nevfs_native) {
        return nevfs_serve_directory(state, port, call, reply_handle);
    }
    if (state->fat32_dynamic) {
        return fsd_fat32_serve_directory(state, port, call, reply_handle);
    }
    if (state->ext4_dynamic) {
        return fsd_ext4_serve_directory(state, port, call, reply_handle);
    }
    int parent = fsd_directory_node(state, call->object_id);
    if (parent < 0) return NEVA_STATUS_STALE;
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        NevaDirectoryInfoV1* info =
            (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = 1,
            .directory_generation = state->directory_generation,
            .rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA
                | (state->kind == FSD_NEVFS
                       ? HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE
                           | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_WRITE_DATA
                           | HANDLE_RIGHT_METADATA_WRITE
                       : 0),
            .flags = (uint32_t)parent >= FSD_TREE_NODE_BASE
                ? NEVA_DIRECTORY_INFO_FLAG_HAS_MODE : 0,
            .mode = (uint32_t)parent >= FSD_TREE_NODE_BASE
                ? (state->nodes[parent].mode & 0777U) : 0,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_SET_METADATA) {
        if (state->kind != FSD_NEVFS || (uint32_t)parent < FSD_TREE_NODE_BASE
            || call->caller_euid != 0U) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        const NevaFileMetadataV1* meta = NULL;
        if (!fsd_valid_file_metadata(call, &meta)) return NEVA_STATUS_INVALID_ARGUMENT;
        FsdTree* tree = &state->tree;
        if (tree->failed) return NEVA_STATUS_IO;
        if (meta->expected_change_generation != state->directory_generation) {
            return NEVA_STATUS_STALE;
        }
        uint32_t index = (uint32_t)parent - FSD_TREE_NODE_BASE;
        tree->next = tree->current;
        tree->next.nodes[index].mode = (uint16_t)(meta->mode & 0777U);
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        fsd_tree_publish(state);
        state->directory_generation++;
        fsd_epoch_bump_dac(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_ENUMERATE) {
        return serve_enumerate(state, (uint32_t)parent, call);
    }
    if (call->method == DIRECTORY_RPC_CREATE
        || call->method == DIRECTORY_RPC_REMOVE) {
        return state->kind == FSD_NEVFS
            ? mutate_create_remove(state, port, (uint32_t)parent,
                                   call, reply_handle)
            : NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method == DIRECTORY_RPC_RENAME
        || call->method == DIRECTORY_RPC_LINK) {
        return state->kind == FSD_NEVFS
            ? mutate_rename_link(state, port, (uint32_t)parent, call)
            : NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method == DIRECTORY_RPC_SYMLINK) {
        return state->kind == FSD_NEVFS
            ? NEVA_STATUS_NOT_SUPPORTED : NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method == DIRECTORY_RPC_SYNC) {
        if (call->payload_length != 0) return NEVA_STATUS_INVALID_ARGUMENT;
        return state->kind == FSD_NEVFS && fsd_journal_flush(state) < 0
            ? NEVA_STATUS_IO : NEVA_STATUS_OK;
    }
    if (call->method != DIRECTORY_RPC_LOOKUP) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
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
    int node = fsd_find_child(state, (uint32_t)parent,
                              (uint8_t*)request + request->path_offset,
                              request->path_length);
    if (node < 0) return NEVA_STATUS_NOT_FOUND;
    if (state->nodes[node].kind == NEVA_FS_KIND_FILE
        && fsd_file_method_mask(state, (uint32_t)node,
                                request->requested_rights) == 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    *reply_handle = fsd_mint_node(
        state, port, (uint32_t)node, request->requested_rights);
    if (!*reply_handle) return NEVA_STATUS_NO_MEMORY;
    fsd_resolve_write_meta(
        request, state->nodes[node].kind, state->nodes[node].mode & 0777U,
        0U, 0U, state->nodes[node].generation,
        state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY
            ? 0ULL
            : (node == FSD_OVERLAY_NODE
                   ? (uint64_t)state->overlay.data_length
                   : state->nodes[node].size));
    return NEVA_STATUS_OK;
}
