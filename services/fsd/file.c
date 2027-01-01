#include "fsd_internal.h"

#define FSD_LOCK_ALIVE_PROBE_CAP 4U

void fsd_file_locks_clear_inode(FsdState* state, uint32_t ino) {
    if (!state || state->active_lock_count == 0U) return;
    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        if (state->file_locks[i].active && state->file_locks[i].ino == ino) {
            state->file_locks[i].active = 0;
            if (state->active_lock_count > 0U) state->active_lock_count--;
        }
    }
}

// Query a single PID via O(1) SYSTEM_RPC_PROC_INFO_SINGLE (48 B, no 1024-thread
// dump). Returns 1 if alive (or conservatively on access-denied/error), 0 if
// confirmed dead (NEVA_STATUS_NOT_FOUND).
static int fsd_pid_alive_single(uint32_t sys_handle, uint32_t pid) {
    if (!sys_handle || pid == 0U) return 1;
    NevaProcInfoSingleV1 info = { 0 };
    int64_t status = (int64_t)sys_rpc5(
        sys_handle, SYSTEM_RPC_PROC_INFO_SINGLE,
        (uint64_t)(uintptr_t)&info, sizeof(info), pid);
    if (status == NEVA_STATUS_NOT_FOUND) return 0;
    return 1;
}

// Reap all locks held by a specific conflicting PID if it is no longer alive.
// Called with fsd_lock held; releases lock across the O(1) kernel RPC.
// Returns 1 if PID was confirmed dead (and its locks cleared), 0 if alive.
static int fsd_reap_pid_if_dead(FsdState* state, uint32_t pid) {
    if (!state || !state->system || pid == 0U) return 0;
    uint32_t sys_handle = state->system;
    fsd_unlock(state);

    int alive = fsd_pid_alive_single(sys_handle, pid);

    fsd_lock(state);
    if (alive) return 0;
    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        FsdFileLockEntry* l = &state->file_locks[i];
        if (l->active && l->owner_pid == pid) {
            l->active = 0;
            if (state->active_lock_count > 0U) state->active_lock_count--;
        }
    }
    return 1;
}

// Full-table dead-PID sweep used only when all FSD_FILE_LOCK_MAX slots are
// occupied. Deduplicates owner PIDs and checks each with O(1)
// SYSTEM_RPC_PROC_INFO_SINGLE outside fsd_lock.
static void fsd_reap_all_dead_file_locks(FsdState* state) {
    if (!state || !state->system || state->active_lock_count == 0U) return;
    uint32_t sys_handle = state->system;
    uint32_t unique_pids[FSD_FILE_LOCK_MAX];
    uint8_t dead_flags[FSD_FILE_LOCK_MAX];
    uint32_t unique_count = 0U;

    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        const FsdFileLockEntry* l = &state->file_locks[i];
        if (!l->active || l->owner_pid == 0U) continue;
        int seen = 0;
        for (uint32_t u = 0; u < unique_count; u++) {
            if (unique_pids[u] == l->owner_pid) {
                seen = 1;
                break;
            }
        }
        if (!seen) unique_pids[unique_count++] = l->owner_pid;
    }
    if (unique_count == 0U) return;

    fsd_unlock(state);
    uint32_t dead_count = 0U;
    for (uint32_t u = 0; u < unique_count; u++) {
        dead_flags[u] = fsd_pid_alive_single(sys_handle, unique_pids[u]) ? 0U : 1U;
        if (dead_flags[u]) dead_count++;
    }
    fsd_lock(state);

    if (dead_count == 0U) return;
    for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
        FsdFileLockEntry* l = &state->file_locks[i];
        if (!l->active) continue;
        for (uint32_t u = 0; u < unique_count; u++) {
            if (dead_flags[u] && l->owner_pid == unique_pids[u]) {
                l->active = 0;
                if (state->active_lock_count > 0U) state->active_lock_count--;
                break;
            }
        }
    }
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
    uint32_t owner_tgid = fsd_caller_tgid(call);
    uint64_t start = req->start;
    uint64_t end = (req->length == 0 || req->length > UINT64_MAX - start)
        ? UINT64_MAX : (start + req->length);
    if (req->op == FSD_FILE_LOCK_UNLOCK) {
        if (state->active_lock_count == 0U) return NEVA_STATUS_OK;
        for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
            FsdFileLockEntry* l = &state->file_locks[i];
            if (!l->active || l->ino != ino || l->gen != gen
                || l->owner_pid != owner_tgid) continue;
            if (l->end <= start || l->start >= end) continue;
            if (start <= l->start && end >= l->end) {
                l->active = 0;
                if (state->active_lock_count > 0U) state->active_lock_count--;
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
                        state->active_lock_count++;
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

    uint32_t checked_alive_pid = 0U;
    uint32_t alive_probes = 0U;
    uint32_t dead_reaps = 0U;
    int table_swept = 0;
retry_lock:
    if (state->active_lock_count > 0U) {
        for (uint32_t i = 0; i < FSD_FILE_LOCK_MAX; i++) {
            FsdFileLockEntry* l = &state->file_locks[i];
            if (!l->active || l->ino != ino || l->gen != gen
                || l->owner_pid == owner_tgid) continue;
            if (l->end <= start || l->start >= end) continue;
            if (want_excl || l->kind == FSD_FILE_LOCK_EXCLUSIVE) {
                uint32_t holder = l->owner_pid;
                if (holder != checked_alive_pid
                    && alive_probes < FSD_LOCK_ALIVE_PROBE_CAP
                    && dead_reaps < FSD_FILE_LOCK_MAX
                    && state->system) {
                    int was_dead = fsd_reap_pid_if_dead(state, holder);
                    if (state->nevfs_native) {
                        NevfsInode chk;
                        if (nevfs_validate_inode(&state->nevfs, ino, gen,
                                                 NEVFS_KIND_FILE, &chk)
                            != NEVFS_OK) {
                            return NEVA_STATUS_STALE;
                        }
                    }
                    if (was_dead) {
                        dead_reaps++;
                    } else {
                        checked_alive_pid = holder;
                        alive_probes++;
                    }
                    goto retry_lock;
                }
                req->holder_pid = holder;
                req->holder_op = l->kind;
                return req->op == FSD_FILE_LOCK_GETLK
                    ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
            }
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
            && l->owner_pid == owner_tgid
            && l->start == start && l->end == end) {
            l->kind = (uint8_t)req->op;
            return NEVA_STATUS_OK;
        }
        if (!l->active && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx < 0) {
        if (!table_swept && state->system) {
            table_swept = 1;
            fsd_reap_all_dead_file_locks(state);
            if (state->nevfs_native) {
                NevfsInode chk;
                if (nevfs_validate_inode(&state->nevfs, ino, gen,
                                         NEVFS_KIND_FILE, &chk) != NEVFS_OK) {
                    return NEVA_STATUS_STALE;
                }
            }
            goto retry_lock;
        }
        return NEVA_STATUS_LIMIT_REACHED;
    }
    state->file_locks[free_idx] = (FsdFileLockEntry){
        .active = 1,
        .kind = (uint8_t)req->op,
        .ino = ino,
        .gen = gen,
        .owner_pid = owner_tgid,
        .start = start,
        .end = end,
    };
    state->active_lock_count++;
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
    if ((!write && call->method != REMOTE_FILE_RPC_READ_AT)
        || call->payload_length < sizeof(NevaFileIoV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (void*)(uintptr_t)call->arg0;
    uint64_t limit = write ? FSD_TREE_FILE_BYTES : stored->length;
    if (io->magic != NEVA_FILE_IO_MAGIC || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->reserved || io->offset > limit
        || io->data_length > limit - io->offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (io->expected_change_generation != tree->current.generation) return NEVA_STATUS_STALE;
    if (io->flags == FSD_FILE_IO_FLAG_INLINE) {
        if (call->handle != NEVA_INVALID_HANDLE
            || io->data_region_handle != 0U
            || io->data_offset != sizeof(NevaFileIoV1)
            || io->data_length > FSD_FILE_IO_INLINE_MAX
            || call->payload_length != sizeof(NevaFileIoV1) + io->data_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint8_t* inline_buf = (uint8_t*)io + sizeof(NevaFileIoV1);
        if (write) {
            tree->next = tree->current;
            if (io->offset > stored->length) {
                memset(tree->next.data[stored->data_slot] + stored->length,
                       0, io->offset - stored->length);
            }
            memcpy(tree->next.data[stored->data_slot] + io->offset,
                   inline_buf, io->data_length);
            if (io->offset + io->data_length > stored->length) {
                tree->next.nodes[index].length =
                    (uint16_t)(io->offset + io->data_length);
            }
            if (fsd_tree_commit(tree)) return NEVA_STATUS_IO;
            fsd_tree_publish(state);
        } else {
            memcpy(inline_buf, tree->current.data[stored->data_slot] + io->offset,
                   io->data_length);
        }
        return NEVA_STATUS_OK;
    }
    if (io->flags != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
    if (call->payload_length != sizeof(NevaFileIoV1) || !call->handle) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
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

static int64_t nevfs_serve_file(FsdState* state, uint32_t port,
                                const NevaServiceInvocation* call,
                                uint32_t* reply_handle) {
    uint32_t ino = 0, gen = 0;
    uint64_t file_caps = 0ULL;
    if (fsd_nevfs_decode_id_caps(call->object_id, FSD_NEVFS_FILE_TAG,
                                 &ino, &gen, &file_caps) < 0) {
        return NEVA_STATUS_STALE;
    }

    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        fsd_lock(state);
        NevfsInode inode;
        int vrc = nevfs_validate_inode(&state->nevfs, ino, gen,
                                       NEVFS_KIND_FILE, &inode);
        if (vrc != NEVFS_OK) {
            fsd_unlock(state);
            return fsd_nevfs_status(vrc);
        }
        fsd_reap_orphans(state, port, 1);
        fsd_unlock(state);
        return fsd_nevfs_status(fsd_nevfs_sync_unlocked(state));
    }

    if (call->method == REMOTE_FILE_RPC_READ_AT
        || call->method == REMOTE_FILE_RPC_WRITE_AT) {
        int write = call->method == REMOTE_FILE_RPC_WRITE_AT;
        if (call->payload_length < sizeof(NevaFileIoV1)) {
            return NEVA_STATUS_NOT_SUPPORTED;
        }
        NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
        if (io->magic != NEVA_FILE_IO_MAGIC
            || io->version != NEVA_FILESYSTEM_ABI_VERSION
            || io->size != sizeof(*io) || io->reserved != 0) {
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
            fsd_lock(state);
            NevfsInode inode;
            int vrc = nevfs_validate_inode(&state->nevfs, ino, gen,
                                           NEVFS_KIND_FILE, &inode);
            if (vrc != NEVFS_OK) {
                fsd_unlock(state);
                return fsd_nevfs_status(vrc);
            }
            if ((inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK) {
                fsd_unlock(state);
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            uint64_t limit = write ? NEVFS_MAX_FILE_SIZE : inode.size;
            if (io->offset > limit || io->data_length > limit - io->offset) {
                fsd_unlock(state);
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
            uint8_t* inline_buf = (uint8_t*)io + sizeof(NevaFileIoV1);
            int rc;
            if (write) {
                uint32_t new_cgen = inode.change_gen;
                rc = nevfs_write_at(&state->nevfs, ino, gen,
                                    (uint32_t)io->expected_change_generation,
                                    io->offset, inline_buf,
                                    io->data_length, &new_cgen);
                if (rc == NEVFS_OK) {
                    uint64_t end_off = io->offset + io->data_length;
                    uint64_t new_size = end_off > inode.size ? end_off : inode.size;
                    fsd_pager_invalidate_range(
                        state, ino, io->offset, io->data_length, new_size,
                        ((uint64_t)inode.generation << 32) | new_cgen);
                }
            } else {
                rc = nevfs_read_at_inode(&state->nevfs, &inode, io->offset,
                                         inline_buf, io->data_length);
            }
            fsd_unlock(state);
            return fsd_nevfs_status(rc);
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
        // Keep SHM validation and mapping outside fsd_lock to avoid stalling
        // concurrent workers across kernel page-table/TLBI operations.
        NevaStatus shm_status = fsd_shm_validate(
            call->handle, io->data_offset, io->data_length, !write);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        void* mapping = NULL;
        if (io->data_length > 0U) {
            mapping = sys_shm_map(call->handle);
            if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
        }

        fsd_lock(state);
        NevfsInode inode;
        int vrc = nevfs_validate_inode(&state->nevfs, ino, gen,
                                       NEVFS_KIND_FILE, &inode);
        NevaStatus status = NEVA_STATUS_OK;
        if (vrc != NEVFS_OK) {
            status = fsd_nevfs_status(vrc);
        } else if ((inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK) {
            status = NEVA_STATUS_INVALID_ARGUMENT;
        } else {
            uint64_t limit = write ? NEVFS_MAX_FILE_SIZE : inode.size;
            if (io->offset > limit || io->data_length > limit - io->offset) {
                status = NEVA_STATUS_INVALID_ARGUMENT;
            } else {
                uint8_t* data_ptr = mapping
                    ? ((uint8_t*)mapping + io->data_offset) : NULL;
                int rc;
                if (write) {
                    uint32_t new_cgen = inode.change_gen;
                    rc = nevfs_write_at(&state->nevfs, ino, gen,
                                        (uint32_t)io->expected_change_generation,
                                        io->offset, data_ptr,
                                        io->data_length, &new_cgen);
                    if (rc == NEVFS_OK) {
                        uint64_t end_off = io->offset + io->data_length;
                        uint64_t new_size = end_off > inode.size
                            ? end_off : inode.size;
                        fsd_pager_invalidate_range(
                            state, ino, io->offset, io->data_length, new_size,
                            ((uint64_t)inode.generation << 32) | new_cgen);
                    }
                } else {
                    rc = nevfs_read_at_inode(&state->nevfs, &inode, io->offset,
                                             data_ptr, io->data_length);
                }
                status = fsd_nevfs_status(rc);
            }
        }
        fsd_unlock(state);

        if (mapping && sys_shm_unmap(call->handle) < 0) {
            return NEVA_STATUS_BAD_STATE;
        }
        return status;
    }

    fsd_lock(state);
    NevfsInode inode;
    int vrc = nevfs_validate_inode(&state->nevfs, ino, gen,
                                   NEVFS_KIND_FILE, &inode);
    if (vrc != NEVFS_OK) {
        fsd_unlock(state);
        return fsd_nevfs_status(vrc);
    }
    int is_symlink = (inode.mode & NEVFS_S_IFMT) == NEVFS_S_IFLNK;
    if (call->method == REMOTE_FILE_RPC_READLINK) {
        if (!is_symlink) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t copy_len = inode.size < call->payload_length
            ? inode.size : call->payload_length;
        if (copy_len > 0U && call->arg0 == 0ULL) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (copy_len > 0U) {
            int rc = nevfs_read_at_inode(&state->nevfs, &inode, 0ULL,
                                         (uint8_t*)(uintptr_t)call->arg0,
                                         copy_len);
            if (rc != NEVFS_OK) {
                fsd_unlock(state);
                return fsd_nevfs_status(rc);
            }
        }
        fsd_unlock(state);
        return (int64_t)copy_len;
    }
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info = (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = fsd_nevfs_object_id(
                FSD_NEVFS_FILE_TAG, ino, inode.generation),
            .object_generation = inode.generation,
            .rights = is_symlink
                ? (HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA)
                : (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ
                   | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_METADATA_WRITE
                   | ((inode.mode & 0111U) != 0 ? HANDLE_RIGHT_EXECUTE_MAP : 0)),
            .byte_size = inode.size,
            .change_generation = inode.change_gen,
            .mode = inode.mode,
            .uid = inode.uid,
            .gid = inode.gid,
            .link_count = inode.links_count,
            .flags = is_symlink ? NEVA_FILE_FLAG_SYMLINK : 0U,
            .mtime_sec = (uint32_t)inode.mtime,
        };
        fsd_unlock(state);
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_OPEN_PAGER
        && call->payload_length == 0) {
        if (is_symlink) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        *reply_handle = fsd_mint_object(
            port, NEVA_OBJECT_TYPE_PAGER_FILE, NEVA_PAGER_FILE_INTERFACE_ID,
            fsd_nevfs_object_id_caps(FSD_NEVFS_PAGER_TAG, ino, inode.generation,
                                     file_caps & FSD_DIR_CAP_WRITE),
            fsd_method_mask(PAGER_FILE_RPC_QUERY,
                            PAGER_FILE_RPC_CREATE_VM_OBJECT)
                | (1U << (PAGER_FILE_RPC_QUERY_CACHE - 1U)));
        if (*reply_handle) fsd_pager_bloom_set(state, ino);
        fsd_unlock(state);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        if (is_symlink) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const NevaFileResizeV1* resize =
            (const NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > NEVFS_MAX_FILE_SIZE) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        int rc = nevfs_resize(&state->nevfs, ino, gen,
                              (uint32_t)resize->expected_change_generation,
                              resize->byte_size);
        if (rc == NEVFS_OK) {
            NevfsInode updated;
            if (nevfs_validate_inode(&state->nevfs, ino, gen,
                                     NEVFS_KIND_FILE, &updated) == NEVFS_OK) {
                fsd_pager_resize_inode(
                    state, ino, updated.size,
                    ((uint64_t)updated.generation << 32) | updated.change_gen);
            } else {
                fsd_pager_invalidate_inode(state, ino);
            }
        }
        fsd_unlock(state);
        return fsd_nevfs_status(rc);
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA) {
        const NevaFileMetadataV1* meta = NULL;
        if (!fsd_valid_file_metadata(call, &meta)) {
            fsd_unlock(state);
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus status = fsd_apply_nevfs_metadata(state, ino, gen,
                                                     &inode, call, meta);
        if (status == NEVA_STATUS_OK
            && (meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            fsd_pager_invalidate_inode(state, ino);
        }
        fsd_unlock(state);
        return status;
    }
    if (call->method == FSD_FILE_RPC_LOCK) {
        NevaStatus status = fsd_handle_file_lock(state, ino, gen, call);
        fsd_unlock(state);
        return status;
    }
    fsd_unlock(state);
    return NEVA_STATUS_NOT_SUPPORTED;
}

int64_t fsd_serve_file(FsdState* state, uint32_t port,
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
    if (call->method == REMOTE_FILE_RPC_READLINK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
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
            .mode = NEVFS_S_IFREG | (state->nodes[node].mode & 0777U),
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
        || call->payload_length < sizeof(NevaFileIoV1)) {
        return call->method == REMOTE_FILE_RPC_WRITE_AT
            ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    int write = call->method == REMOTE_FILE_RPC_WRITE_AT;
    uint64_t limit = write ? FSD_OVERLAY_DATA_MAX : byte_size;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->reserved != 0
        || io->offset > limit || io->data_length > limit - io->offset) {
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
        uint8_t* inline_buf = (uint8_t*)io + sizeof(NevaFileIoV1);
        if (write) {
            if (node != FSD_OVERLAY_NODE) return NEVA_STATUS_ACCESS_DENIED;
            memcpy(state->overlay.data + io->offset, inline_buf, io->data_length);
            if (io->offset + io->data_length > state->overlay.data_length) {
                state->overlay.data_length =
                    (uint16_t)(io->offset + io->data_length);
            }
            return fsd_journal_commit(state) == 0 ? NEVA_STATUS_OK : NEVA_STATUS_IO;
        }
        if (node == FSD_OVERLAY_NODE) {
            memcpy(inline_buf, state->overlay.data + io->offset, io->data_length);
        } else {
            uint32_t sector_offset = (uint32_t)(io->offset % 512U);
            uint32_t sector_count = (sector_offset + io->data_length + 511U) / 512U;
            if (sector_count == 0) sector_count = 1;
            if (sector_count > 16U
                || fsd_block_submit(state, state->nodes[node].start_sector
                                        + io->offset / 512U,
                                    sector_count, state->data) < 0) {
                return NEVA_STATUS_IO;
            }
            memcpy(inline_buf, state->data + sector_offset, io->data_length);
        }
        return NEVA_STATUS_OK;
    }
    if (io->flags != 0U) return NEVA_STATUS_INVALID_ARGUMENT;
    if (call->payload_length != sizeof(NevaFileIoV1)
        || call->handle == NEVA_INVALID_HANDLE) {
        return write ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_NOT_SUPPORTED;
    }
    if (io->data_offset > FSD_FILE_IO_BYTES
        || io->data_length > FSD_FILE_IO_BYTES - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus shm_status = fsd_shm_validate(
        call->handle, io->data_offset, io->data_length, !write);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
    void* mapping = sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (write) {
        if (node != FSD_OVERLAY_NODE) {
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
