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
        || request->data_offset > FSD_DATA_BYTES
        || request->data_length > FSD_DATA_BYTES - request->data_offset
        || (uint32_t)request->entry_capacity
               * sizeof(NevaDirectoryEntryV1) > request->data_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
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

static int valid_mutation(const NevaServiceInvocation* call,
                          NevaFsMutationV1** request, uint8_t** name) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0 || (*request)->name_length > 31
        || call->payload_length
               != sizeof(**request) + (*request)->name_length) return 0;
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    for (uint16_t i = 0; i < (*request)->name_length; i++) {
        if ((*name)[i] < 0x20U || (*name)[i] > 0x7EU
            || (*name)[i] == '/' || (*name)[i] == '\\') return 0;
    }
    if (((*request)->name_length == 1 && (*name)[0] == '.')
        || ((*request)->name_length == 2 && (*name)[0] == '.' && (*name)[1] == '.')) return 0;
    return 1;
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
    if (call->method == DIRECTORY_RPC_CREATE) {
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
        || meta->fields != NEVA_METADATA_FIELD_MODE
        || (meta->mode & ~0777U) != 0
        || meta->reserved != 0) {
        return 0;
    }
    *meta_out = meta;
    return 1;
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
    return NEVA_STATUS_OK;
}

static NevaStatus mutate_rename_link(FsdState* state, uint32_t parent,
                                     const NevaServiceInvocation* call) {
    uint32_t dst_parent = parent;
    if (call->handle != NEVA_INVALID_HANDLE) {
        NevaRemoteObjectInfoV2 remote = { 0 };
        NevaStatus q = (NevaStatus)(int64_t)sys_rpc(
            call->handle, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote));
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
        || request->source_name_length > 31
        || request->target_name_length == 0
        || request->target_name_length > 31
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
    return NEVA_STATUS_OK;
}

NevaStatus fsd_serve_directory(FsdState* state, uint32_t port,
                                  const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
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
        if (state->kind != FSD_NEVFS || (uint32_t)parent < FSD_TREE_NODE_BASE) {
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
            ? mutate_rename_link(state, (uint32_t)parent, call)
            : NEVA_STATUS_ACCESS_DENIED;
    }
    if (call->method != DIRECTORY_RPC_LOOKUP) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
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
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
}

