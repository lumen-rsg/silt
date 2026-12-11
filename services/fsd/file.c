#include "fsd_internal.h"

static NevaStatus tree_file(FsdState* state, uint32_t node, const NevaServiceInvocation* call) {
    FsdTree* tree = &state->tree;
    if (tree->failed) return NEVA_STATUS_IO;
    uint32_t index = node - FSD_TREE_NODE_BASE;
    const FsdTreeNode* stored = &tree->current.nodes[index];
    if (call->method == REMOTE_FILE_RPC_RESIZE && call->payload_length == sizeof(NevaFileResizeV1)) {
        const NevaFileResizeV1* resize = (void*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize) || resize->byte_size > FSD_TREE_FILE_BYTES)
            return NEVA_STATUS_INVALID_ARGUMENT;
        if (resize->expected_change_generation != tree->current.generation) return NEVA_STATUS_STALE;
        tree->next = tree->current;
        uint16_t length = (uint16_t)resize->byte_size;
        if (length > stored->length) memset(tree->next.data[stored->data_slot] + stored->length, 0, length - stored->length);
        tree->next.nodes[index].length = length;
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        fsd_tree_publish(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA) {
        const NevaFileMetadataV1* meta = NULL;
        if (!fsd_valid_file_metadata(call, &meta)) return NEVA_STATUS_INVALID_ARGUMENT;
        if (meta->expected_change_generation != tree->current.generation) {
            return NEVA_STATUS_STALE;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            tree->next = tree->current;
            tree->next.nodes[index].mode = (uint16_t)(meta->mode & 0777U);
            if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
            fsd_tree_publish(state);
        }
        return NEVA_STATUS_OK;
    }
    int write = call->method == REMOTE_FILE_RPC_WRITE_AT;
    if ((!write && call->method != REMOTE_FILE_RPC_READ_AT) || call->payload_length != sizeof(NevaFileIoV1)
        || !call->handle) return NEVA_STATUS_NOT_SUPPORTED;
    NevaFileIoV1* io = (void*)(uintptr_t)call->arg0;
    uint64_t limit = write ? FSD_TREE_FILE_BYTES : stored->length;
    if (io->magic != NEVA_FILE_IO_MAGIC || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags || io->reserved || io->offset > limit
        || io->data_length > limit - io->offset || io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) return NEVA_STATUS_INVALID_ARGUMENT;
    if (io->expected_change_generation != tree->current.generation) return NEVA_STATUS_STALE;
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (write) {
        tree->next = tree->current;
        if (io->offset > stored->length)
            memset(tree->next.data[stored->data_slot] + stored->length, 0, io->offset - stored->length);
        memcpy(tree->next.data[stored->data_slot] + io->offset, (uint8_t*)mapping + io->data_offset, io->data_length);
        if (io->offset + io->data_length > stored->length)
            tree->next.nodes[index].length = (uint16_t)(io->offset + io->data_length);
    } else memcpy((uint8_t*)mapping + io->data_offset, tree->current.data[stored->data_slot] + io->offset, io->data_length);
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    if (write) {
        if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
        fsd_tree_publish(state);
    }
    return NEVA_STATUS_OK;
}

static NevaStatus nevfs_serve_file(FsdState* state, uint32_t port,
                                   const NevaServiceInvocation* call,
                                   uint32_t* reply_handle) {
    uint32_t ino = 0, gen = 0;
    if (fsd_nevfs_decode_id(call->object_id, FSD_NEVFS_FILE_TAG,
                            &ino, &gen) < 0) {
        return NEVA_STATUS_STALE;
    }
    NevfsInode inode;
    int vrc = nevfs_validate_inode(&state->nevfs, ino, gen,
                                   NEVFS_KIND_FILE, &inode);
    if (vrc != NEVFS_OK) return fsd_nevfs_status(vrc);

    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info = (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = inode.generation,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ
                | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_METADATA_WRITE
                | ((inode.mode & 0111U) != 0 ? HANDLE_RIGHT_EXECUTE_MAP : 0),
            .byte_size = inode.size,
            .change_generation = inode.change_gen,
            .mode = inode.mode & 0777U,
            .uid = inode.uid,
            .gid = inode.gid,
            .mtime_sec = (uint32_t)inode.mtime,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return fsd_nevfs_status(nevfs_sync(&state->nevfs));
    }
    if (call->method == REMOTE_FILE_RPC_OPEN_PAGER
        && call->payload_length == 0) {
        *reply_handle = fsd_mint_object(
            port, NEVA_OBJECT_TYPE_PAGER_FILE, NEVA_PAGER_FILE_INTERFACE_ID,
            fsd_nevfs_object_id(FSD_NEVFS_PAGER_TAG, ino, inode.generation),
            fsd_method_mask(PAGER_FILE_RPC_QUERY,
                            PAGER_FILE_RPC_CREATE_VM_OBJECT)
                | (1U << (PAGER_FILE_RPC_QUERY_CACHE - 1U)));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        const NevaFileResizeV1* resize =
            (const NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > NEVFS_MAX_FILE_SIZE) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        int rc = nevfs_resize(&state->nevfs, ino, gen,
                              (uint32_t)resize->expected_change_generation,
                              resize->byte_size);
        if (rc == NEVFS_OK) fsd_pager_invalidate_inode(state, ino);
        return fsd_nevfs_status(rc);
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA) {
        const NevaFileMetadataV1* meta = NULL;
        if (!fsd_valid_file_metadata(call, &meta)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        int rc = NEVFS_OK;
        uint32_t expected_gen = (uint32_t)meta->expected_change_generation;
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            rc = nevfs_set_mode(&state->nevfs, ino, gen,
                                expected_gen, meta->mode);
            if (rc == NEVFS_OK) fsd_pager_invalidate_inode(state, ino);
            expected_gen = 0;
        }
        if (rc == NEVFS_OK && (meta->fields & NEVA_METADATA_FIELD_MTIME) != 0) {
            rc = nevfs_set_mtime(&state->nevfs, ino, gen,
                                 expected_gen, meta->mtime_sec);
        }
        return fsd_nevfs_status(rc);
    }
    int write = call->method == REMOTE_FILE_RPC_WRITE_AT;
    if ((!write && call->method != REMOTE_FILE_RPC_READ_AT)
        || call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    uint64_t limit = write ? NEVFS_MAX_FILE_SIZE : inode.size;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags || io->reserved
        || io->offset > limit || io->data_length > limit - io->offset
        || io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    int rc;
    if (write) {
        rc = nevfs_write_at(&state->nevfs, ino, gen,
                            (uint32_t)io->expected_change_generation,
                            io->offset, (const uint8_t*)mapping + io->data_offset,
                            io->data_length, NULL);
        if (rc == NEVFS_OK) fsd_pager_invalidate_inode(state, ino);
    } else {
        rc = nevfs_read_at_inode(&state->nevfs, &inode, io->offset,
                                 (uint8_t*)mapping + io->data_offset,
                                 io->data_length);
    }
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return fsd_nevfs_status(rc);
}

NevaStatus fsd_serve_file(FsdState* state, uint32_t port,
                             const NevaServiceInvocation* call,
                             uint32_t* reply_handle) {
    if (state->nevfs_native) {
        return nevfs_serve_file(state, port, call, reply_handle);
    }
    int node_index = fsd_file_node(state, call->object_id);
    if (node_index < 0) return NEVA_STATUS_STALE;
    uint32_t node = (uint32_t)node_index;
    uint64_t byte_size = node == FSD_OVERLAY_NODE
        ? state->overlay.data_length : state->nodes[node].size;
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = call->object_id,
            .object_generation = state->nodes[node].generation,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ
                | (node == FSD_OVERLAY_NODE ? HANDLE_RIGHT_WRITE_DATA : 0)
                | (node >= FSD_TREE_NODE_BASE
                    ? (HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_METADATA_WRITE) : 0)
                | (fsd_node_is_executable(state, node)
                    ? HANDLE_RIGHT_EXECUTE_MAP : 0),
            .byte_size = byte_size,
            .change_generation = node == FSD_OVERLAY_NODE
                ? state->overlay.generation : node >= FSD_TREE_NODE_BASE
                    ? state->tree.current.generation : state->nodes[node].generation,
            .mode = state->nodes[node].mode,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return state->kind == FSD_NEVFS && fsd_journal_flush(state) < 0
            ? NEVA_STATUS_IO : NEVA_STATUS_OK;
    }
    if (node >= FSD_TREE_NODE_BASE) return tree_file(state, node, call);
    if (call->method == REMOTE_FILE_RPC_OPEN_PAGER
        && call->payload_length == 0
        && (fsd_node_is_executable(state, node) || node == FSD_OVERLAY_NODE)) {
        *reply_handle = fsd_mint_object(
            port, NEVA_OBJECT_TYPE_PAGER_FILE, NEVA_PAGER_FILE_INTERFACE_ID,
            state->provider_id + FSD_PAGER_OBJECT_OFFSET + node,
            fsd_method_mask(PAGER_FILE_RPC_QUERY,
                        PAGER_FILE_RPC_CREATE_VM_OBJECT)
                | (1U << (PAGER_FILE_RPC_QUERY_CACHE - 1U)));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE && node == FSD_OVERLAY_NODE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        NevaFileResizeV1* resize =
            (NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > FSD_OVERLAY_DATA_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (resize->byte_size > state->overlay.data_length) {
            memset(state->overlay.data + state->overlay.data_length, 0,
                   resize->byte_size - state->overlay.data_length);
        }
        state->overlay.data_length = (uint16_t)resize->byte_size;
        return fsd_journal_commit(state) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    if ((call->method != REMOTE_FILE_RPC_READ_AT
         && call->method != REMOTE_FILE_RPC_WRITE_AT)
        || call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return call->method == REMOTE_FILE_RPC_WRITE_AT
            ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags != 0 || io->reserved != 0
        || io->offset > (call->method == REMOTE_FILE_RPC_WRITE_AT
                             ? FSD_OVERLAY_DATA_MAX : byte_size)
        || io->data_length > (call->method == REMOTE_FILE_RPC_WRITE_AT
                                  ? FSD_OVERLAY_DATA_MAX : byte_size) - io->offset
        || io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
        if (node != 6U) {
            (void)sys_shm_unmap(call->handle);
            return NEVA_STATUS_ACCESS_DENIED;
        }
        memcpy(state->overlay.data + io->offset,
               (uint8_t*)mapping + io->data_offset, io->data_length);
        if (io->offset + io->data_length > state->overlay.data_length) {
            state->overlay.data_length = (uint16_t)(io->offset + io->data_length);
        }
        if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
        return fsd_journal_commit(state) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
    }
    if (node == FSD_OVERLAY_NODE) {
        memcpy((uint8_t*)mapping + io->data_offset,
               state->overlay.data + io->offset, io->data_length);
    } else {
        uint32_t sector_offset = (uint32_t)(io->offset % 512U);
        uint32_t sector_count = (sector_offset + io->data_length + 511U) / 512U;
        if (sector_count == 0) sector_count = 1;
        if (sector_count > 8
            || fsd_block_submit(state, state->nodes[node].start_sector
                                     + io->offset / 512U,
                            sector_count, state->data) < 0) {
            (void)sys_shm_unmap(call->handle);
            return NEVA_STATUS_IO;
        }
        memcpy((uint8_t*)mapping + io->data_offset,
               state->data + sector_offset, io->data_length);
    }
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return NEVA_STATUS_OK;
}

