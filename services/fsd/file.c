#include "fsd_internal.h"

void fsd_file_locks_clear_inode(FsdState* state, uint32_t ino) {
    if (!state) return;
    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        if (state->file_locks[i].active && state->file_locks[i].ino == ino) {
            state->file_locks[i].active = 0;
        }
    }
}

static int fsd_pid_alive(const FsdState* state, uint32_t pid) {
    if (!state || !state->system || pid == 0) return 1;
    static NevaProcInfoExV1 procs[64];
    int64_t n = (int64_t)sys_rpc(
        state->system, SYSTEM_RPC_PROC_LIST_EX,
        (uint64_t)(uintptr_t)procs, sizeof(procs));
    if (n <= 0) return 1;
    if (n > 64) n = 64;
    for (int64_t i = 0; i < n; i++) {
        if (procs[i].pid == pid) return 1;
    }
    return 0;
}

static NevaStatus fsd_handle_file_lock(FsdState* state, uint32_t ino,
                                       uint32_t gen,
                                       const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(FsdFileLockReqV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    FsdFileLockReqV1* req = (FsdFileLockReqV1*)(uintptr_t)call->arg0;
    if (req->magic != FSD_FILE_LOCK_MAGIC
        || req->version != NEVA_FILESYSTEM_ABI_VERSION
        || req->size != sizeof(*req)
        || (req->flags & ~FSD_FILE_LOCK_FLAG_NONBLOCK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t start = req->start;
    uint64_t end = (req->length == 0 || req->length > UINT64_MAX - start)
        ? UINT64_MAX : (start + req->length);
    if (req->op == FSD_FILE_LOCK_UNLOCK) {
        for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
            FsdFileLockEntry* l = &state->file_locks[i];
            if (!l->active || l->ino != ino || l->gen != gen
                || l->owner_pid != call->caller_pid) continue;
            if (l->end <= start || l->start >= end) continue;
            if (start <= l->start && end >= l->end) {
                l->active = 0;
            } else if (start <= l->start) {
                l->start = end;
            } else if (end >= l->end) {
                l->end = start;
            } else {
                // Split into [l->start, start) and [end, old_end) if slot available
                uint64_t old_end = l->end;
                l->end = start;
                for (uint32_t j = 0; j < FSD_FILE_LOCK_MAX; j++) {
                    if (!state->file_locks[j].active) {
                        state->file_locks[j] = *l;
                        state->file_locks[j].start = end;
                        state->file_locks[j].end = old_end;
                        break;
                    }
                }
            }
        }
        return NEVA_STATUS_OK;
    }
    if (req->op != FSD_FILE_LOCK_SHARED && req->op != FSD_FILE_LOCK_EXCLUSIVE
        && req->op != FSD_FILE_LOCK_GETLK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t want_excl = (req->op == FSD_FILE_LOCK_EXCLUSIVE)
        || (req->op == FSD_FILE_LOCK_GETLK && req->holder_op == FSD_FILE_LOCK_EXCLUSIVE);
    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        FsdFileLockEntry* l = &state->file_locks[i];
        if (!l->active || l->ino != ino || l->gen != gen
            || l->owner_pid == call->caller_pid) continue;
        if (l->end <= start || l->start >= end) continue;
        if (want_excl || l->kind == FSD_FILE_LOCK_EXCLUSIVE) {
            if (!fsd_pid_alive(state, l->owner_pid)) {
                l->active = 0;
                continue;
            }
            req->holder_pid = l->owner_pid;
            req->holder_op = l->kind;
            return req->op == FSD_FILE_LOCK_GETLK
                ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
        }
    }
    if (req->op == FSD_FILE_LOCK_GETLK) {
        req->holder_pid = 0;
        req->holder_op = FSD_FILE_LOCK_UNLOCK;
        return NEVA_STATUS_OK;
    }
    int free_idx = -1;
    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        FsdFileLockEntry* l = &state->file_locks[i];
        if (l->active && l->ino == ino && l->gen == gen
            && l->owner_pid == call->caller_pid
            && l->start == start && l->end == end) {
            l->kind = (uint8_t)req->op;
            return NEVA_STATUS_OK;
        }
        if (!l->active && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx < 0) return NEVA_STATUS_LIMIT_REACHED;
    state->file_locks[free_idx] = (FsdFileLockEntry){
        .active = 1,
        .kind = (uint8_t)req->op,
        .ino = ino,
        .gen = gen,
        .owner_pid = call->caller_pid,
        .start = start,
        .end = end,
    };
    return NEVA_STATUS_OK;
}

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
        if (call->caller_euid != 0U) return NEVA_STATUS_ACCESS_DENIED;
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
    if (call->method == FSD_FILE_RPC_LOCK) {
        return fsd_handle_file_lock(state, node, stored->generation, call);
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
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, io->data_offset, io->data_length, !write);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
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
            .link_count = inode.links_count,
            .mtime_sec = (uint32_t)inode.mtime,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        fsd_reap_orphans(state, port);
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
        if (call->caller_euid != 0U) return NEVA_STATUS_ACCESS_DENIED;
        const NevaFileMetadataV1* meta = NULL;
        if (!fsd_valid_file_metadata(call, &meta)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus status = fsd_apply_nevfs_metadata(state, ino, gen,
                                                     &inode, call, meta);
        if (status == NEVA_STATUS_OK
            && (meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            fsd_pager_invalidate_inode(state, ino);
        }
        return status;
    }
    if (call->method == FSD_FILE_RPC_LOCK) {
        return fsd_handle_file_lock(state, ino, gen, call);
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
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, io->data_offset, io->data_length, !write);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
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
    if (state->fat32_dynamic) {
        return fsd_fat32_serve_file(state, call);
    }
    if (state->ext4_dynamic) {
        return fsd_ext4_serve_file(state, call);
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
    if (call->method == FSD_FILE_RPC_LOCK) {
        return fsd_handle_file_lock(state, node, state->nodes[node].generation, call);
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
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, io->data_offset, io->data_length,
        call->method == REMOTE_FILE_RPC_READ_AT);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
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

