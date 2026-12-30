#include "vfsd_internal.h"

uint32_t vfsd_private_tmp_dir_methods(uint32_t rights) {
    uint32_t methods = 0;
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (DIRECTORY_RPC_QUERY - 1U);
    }
    if ((rights & HANDLE_RIGHT_LOOKUP) != 0) {
        methods |= 1U << (DIRECTORY_RPC_LOOKUP - 1U);
    }
    if ((rights & HANDLE_RIGHT_CREATE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_CREATE - 1U);
    }
    if ((rights & HANDLE_RIGHT_REMOVE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_REMOVE - 1U);
    }
    return methods;
}

#define VFSD_TMP_LOCK_MAX 32U

typedef struct {
    uint8_t active;
    uint8_t kind;
    uint16_t unit;
    uint32_t slot;
    uint32_t generation;
    uint32_t owner_pid;
    uint64_t start;
    uint64_t end;
} VfsTmpLock;

static VfsTmpLock g_tmp_locks[VFSD_TMP_LOCK_MAX];

static void private_tmp_clear_locks(uint16_t unit, uint32_t slot, uint32_t gen) {
    for (uint32_t i = 0; i < VFSD_TMP_LOCK_MAX; i++) {
        if (g_tmp_locks[i].active && g_tmp_locks[i].unit == unit
            && g_tmp_locks[i].slot == slot
            && g_tmp_locks[i].generation == gen) {
            g_tmp_locks[i].active = 0;
        }
    }
}

static NevaStatus private_tmp_handle_lock(uint16_t unit, uint32_t slot,
                                          uint32_t gen,
                                          const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(VfsdFileLockReqV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VfsdFileLockReqV1* req = (VfsdFileLockReqV1*)(uintptr_t)call->arg0;
    if (req->magic != VFSD_FILE_LOCK_MAGIC
        || req->version != NEVA_FILESYSTEM_ABI_VERSION
        || req->size != sizeof(*req)
        || (req->flags & ~VFSD_FILE_LOCK_FLAG_NONBLOCK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t start = req->start;
    uint64_t end = (req->length == 0 || req->length > UINT64_MAX - start)
        ? UINT64_MAX : (start + req->length);
    if (req->op == VFSD_FILE_LOCK_UNLOCK) {
        for (uint32_t i = 0; i < VFSD_TMP_LOCK_MAX; i++) {
            VfsTmpLock* l = &g_tmp_locks[i];
            if (!l->active || l->unit != unit || l->slot != slot
                || l->generation != gen || l->owner_pid != call->caller_pid) {
                continue;
            }
            if (l->end <= start || l->start >= end) continue;
            if (start <= l->start && end >= l->end) {
                l->active = 0;
            } else if (start <= l->start) {
                l->start = end;
            } else if (end >= l->end) {
                l->end = start;
            } else {
                l->end = start;
            }
        }
        return NEVA_STATUS_OK;
    }
    if (req->op != VFSD_FILE_LOCK_SHARED
        && req->op != VFSD_FILE_LOCK_EXCLUSIVE
        && req->op != VFSD_FILE_LOCK_GETLK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint8_t want_excl = (req->op == VFSD_FILE_LOCK_EXCLUSIVE)
        || (req->op == VFSD_FILE_LOCK_GETLK && req->holder_op == VFSD_FILE_LOCK_EXCLUSIVE);
    for (uint32_t i = 0; i < VFSD_TMP_LOCK_MAX; i++) {
        VfsTmpLock* l = &g_tmp_locks[i];
        if (!l->active || l->unit != unit || l->slot != slot
            || l->generation != gen || l->owner_pid == call->caller_pid) {
            continue;
        }
        if (l->end <= start || l->start >= end) continue;
        if (want_excl || l->kind == VFSD_FILE_LOCK_EXCLUSIVE) {
            req->holder_pid = l->owner_pid;
            req->holder_op = l->kind;
            return req->op == VFSD_FILE_LOCK_GETLK
                ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
        }
    }
    if (req->op == VFSD_FILE_LOCK_GETLK) {
        req->holder_pid = 0;
        req->holder_op = VFSD_FILE_LOCK_UNLOCK;
        return NEVA_STATUS_OK;
    }
    int free_idx = -1;
    for (uint32_t i = 0; i < VFSD_TMP_LOCK_MAX; i++) {
        VfsTmpLock* l = &g_tmp_locks[i];
        if (l->active && l->unit == unit && l->slot == slot
            && l->generation == gen && l->owner_pid == call->caller_pid
            && l->start == start && l->end == end) {
            l->kind = (uint8_t)req->op;
            return NEVA_STATUS_OK;
        }
        if (!l->active && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx < 0) return NEVA_STATUS_LIMIT_REACHED;
    g_tmp_locks[free_idx] = (VfsTmpLock){
        .active = 1,
        .kind = (uint8_t)req->op,
        .unit = unit,
        .slot = slot,
        .generation = gen,
        .owner_pid = call->caller_pid,
        .start = start,
        .end = end,
    };
    return NEVA_STATUS_OK;
}

uint32_t vfsd_private_tmp_file_methods(uint32_t rights) {
    uint32_t methods = 0;
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_READ_AT - 1U))
            | (1U << (VFSD_FILE_RPC_LOCK - 1U));
    }
    if ((rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (VFSD_FILE_RPC_LOCK - 1U));
    }
    if ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
    }
    return methods;
}


static int private_tmp_unit(uint64_t object_id, uint64_t base) {
    return object_id > base && object_id <= base + INITD_MAX_UNITS
        ? (int)(object_id - base - 1U) : -1;
}

uint64_t vfsd_private_tmp_file_object_id(uint16_t unit, uint32_t slot,
                                         uint32_t generation) {
    return VFSD_TMP_FILE_TAG
        | (((uint64_t)generation & 0xFFFFFFFFULL) << 24)
        | ((uint64_t)unit * VFSD_TMP_SLOTS + (uint64_t)slot + 1ULL);
}

int vfsd_private_tmp_file_slot(uint64_t object_id, int* slot_out,
                               uint32_t* gen_out) {
    if ((object_id & VFSD_TMP_FILE_TAG_MASK) != VFSD_TMP_FILE_TAG) {
        return -1;
    }
    uint64_t raw_index = object_id & 0xFFFFFFULL;
    uint32_t gen = (uint32_t)((object_id >> 24) & 0xFFFFFFFFULL);
    if (raw_index == 0 || gen == 0
        || raw_index > (uint64_t)INITD_MAX_UNITS * VFSD_TMP_SLOTS) {
        return -1;
    }
    uint64_t index = raw_index - 1U;
    if (slot_out) *slot_out = (int)(index % VFSD_TMP_SLOTS);
    if (gen_out) *gen_out = gen;
    return (int)(index / VFSD_TMP_SLOTS);
}

static int private_tmp_mutation(const NevaServiceInvocation* call,
                                NevaFsMutationV1** request,
                                uint8_t** name) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0
        || (*request)->name_length > NEVA_FS_COMPONENT_MAX
        || call->payload_length != sizeof(**request) + (*request)->name_length) {
        return 0;
    }
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    for (uint16_t index = 0; index < (*request)->name_length; index++) {
        if ((*name)[index] < 0x20U || (*name)[index] > 0x7EU
            || (*name)[index] == '/' || (*name)[index] == '\\') return 0;
    }
    if (((*request)->name_length == 1U && (*name)[0] == '.')
        || ((*request)->name_length == 2U && (*name)[0] == '.'
            && (*name)[1] == '.')) {
        return 0;
    }
    return 1;
}

NevaStatus vfsd_serve_private_tmp_directory(
        const NevaServiceInvocation* call, uint32_t* reply_handle) {
    int unit = private_tmp_unit(call->object_id, VFSD_TMP_DIRECTORY_BASE);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        uint32_t dir_gen = 1U;
        for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
            dir_gen += g_private_tmp[unit][slot].generation;
        }
        NevaDirectoryInfoV1* info =
            (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + unit + 1U,
            .object_id = call->object_id,
            .object_generation = 1,
            .directory_generation = dir_gen,
            .rights = VFSD_WRITABLE_RIGHTS,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_LOOKUP) {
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
            return NEVA_STATUS_NOT_FOUND;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint32_t methods = vfsd_private_tmp_file_methods(request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
            VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
            if (!temporary->present
                || request->path_length != temporary->name_length
                || !bytes_equal((uint8_t*)request + request->path_offset,
                                temporary->name, request->path_length)) {
                continue;
            }
            *reply_handle = vfsd_mint_object(
                NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
                vfsd_private_tmp_file_object_id(
                    (uint16_t)unit, slot, temporary->generation),
                methods);
            return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
        }
        return NEVA_STATUS_NOT_FOUND;
    }
    NevaFsMutationV1* request;
    uint8_t* name;
    if ((call->method != DIRECTORY_RPC_CREATE
         && call->method != DIRECTORY_RPC_REMOVE)
        || !private_tmp_mutation(call, &request, &name)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->kind != NEVA_FS_KIND_FILE) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint32_t methods = vfsd_private_tmp_file_methods(
            request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        int free_slot = -1;
        for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
            VfsPrivateTmp* candidate = &g_private_tmp[unit][slot];
            if (candidate->present) {
                if (request->name_length == candidate->name_length
                    && bytes_equal(name, candidate->name, request->name_length)) {
                    return NEVA_STATUS_ALREADY_EXISTS;
                }
            } else if (free_slot < 0) {
                free_slot = (int)slot;
            }
        }
        if (free_slot < 0) return NEVA_STATUS_LIMIT_REACHED;
        VfsPrivateTmp* temporary = &g_private_tmp[unit][free_slot];
        temporary->generation++;
        if (temporary->generation == 0) temporary->generation = 1U;
        *reply_handle = vfsd_mint_object(
            NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
            vfsd_private_tmp_file_object_id(
                (uint16_t)unit, (uint32_t)free_slot, temporary->generation),
            methods);
        if (!*reply_handle) {
            return NEVA_STATUS_NO_MEMORY;
        }
        temporary->present = 1;
        temporary->name_length = (uint8_t)request->name_length;
        temporary->data_length = 0;
        temporary->change_generation = 1U;
        temporary->mtime_sec = vfsd_now_sec();
        temporary->mode = 0600;
        memcpy(temporary->name, name, request->name_length);
        return NEVA_STATUS_OK;
    }
    for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
        VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
        if (!temporary->present || request->name_length != temporary->name_length
            || !bytes_equal(name, temporary->name, request->name_length)) {
            continue;
        }
        private_tmp_clear_locks((uint16_t)unit, slot, temporary->generation);
        uint32_t next_gen = temporary->generation + 1U;
        if (next_gen == 0) next_gen = 1U;
        memset(temporary, 0, sizeof(*temporary));
        temporary->generation = next_gen;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_FOUND;
}

NevaStatus vfsd_serve_private_tmp_file(const NevaServiceInvocation* call) {
    int slot = 0;
    uint32_t gen = 0;
    int unit = vfsd_private_tmp_file_slot(call->object_id, &slot, &gen);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp
        || !g_private_tmp[unit][slot].present
        || g_private_tmp[unit][slot].generation != gen) return NEVA_STATUS_STALE;
    VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + unit + 1U,
            .object_id = call->object_id,
            .object_generation = temporary->generation,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
            .byte_size = temporary->data_length,
            .change_generation = temporary->change_generation,
            .mode = temporary->mode ? temporary->mode : 0600,
            .mtime_sec = (uint32_t)temporary->mtime_sec,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA
        && call->payload_length == sizeof(NevaFileMetadataV1)) {
        NevaFileMetadataV1* meta =
            (NevaFileMetadataV1*)(uintptr_t)call->arg0;
        if (meta->magic != NEVA_FILE_METADATA_MAGIC
            || meta->version != NEVA_FILESYSTEM_ABI_VERSION
            || meta->size != sizeof(*meta)
            || meta->fields == 0
            || (meta->fields & ~NEVA_METADATA_FIELDS_MASK) != 0
            || ((meta->fields & NEVA_METADATA_FIELD_MTIME) == 0 && meta->mtime_sec != 0)
            || ((meta->fields & NEVA_METADATA_FIELD_UID) == 0 && meta->owner_uid != 0)
            || ((meta->fields & NEVA_METADATA_FIELD_GID) == 0 && meta->owner_gid != 0)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (meta->expected_change_generation != 0
            && meta->expected_change_generation != temporary->change_generation) {
            return NEVA_STATUS_STALE;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            temporary->mode = (uint16_t)(meta->mode & 0777U);
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MTIME) != 0) {
            temporary->mtime_sec = meta->mtime_sec;
        }
        temporary->change_generation++;
        if (temporary->change_generation == 0) temporary->change_generation = 1U;
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        NevaFileResizeV1* resize = (NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > VFSD_TMP_DATA_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (resize->byte_size > temporary->data_length) {
            memset(temporary->data + temporary->data_length, 0,
                   resize->byte_size - temporary->data_length);
        } else if (resize->byte_size < temporary->data_length) {
            memset(temporary->data + resize->byte_size, 0,
                   temporary->data_length - resize->byte_size);
        }
        temporary->data_length = (uint16_t)resize->byte_size;
        temporary->mtime_sec = vfsd_now_sec();
        temporary->change_generation++;
        if (temporary->change_generation == 0) temporary->change_generation = 1U;
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    if (call->method == VFSD_FILE_RPC_LOCK) {
        return private_tmp_handle_lock((uint16_t)unit, (uint32_t)slot, gen, call);
    }
    if ((call->method != REMOTE_FILE_RPC_READ_AT
         && call->method != REMOTE_FILE_RPC_WRITE_AT)
        || call->payload_length != sizeof(NevaFileIoV1) || !call->handle) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    uint64_t ceiling = call->method == REMOTE_FILE_RPC_WRITE_AT
        ? VFSD_TMP_DATA_MAX : temporary->data_length;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->flags != 0 || io->reserved != 0
        || io->offset > ceiling || io->data_length > ceiling - io->offset
        || io->data_offset > 4096U
        || io->data_length > 4096U - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus shm_status = vfsd_shm_validate(
        call->handle, io->data_offset, io->data_length,
        call->method == REMOTE_FILE_RPC_READ_AT);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
    uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
        if (io->offset > temporary->data_length) {
            memset(temporary->data + temporary->data_length, 0,
                   io->offset - temporary->data_length);
        }
        memcpy(temporary->data + io->offset, mapping + io->data_offset,
               io->data_length);
        if (io->offset + io->data_length > temporary->data_length) {
            temporary->data_length = (uint16_t)(io->offset + io->data_length);
        }
        temporary->mtime_sec = vfsd_now_sec();
        temporary->change_generation++;
        if (temporary->change_generation == 0) temporary->change_generation = 1U;
    } else {
        memcpy(mapping + io->data_offset, temporary->data + io->offset,
               io->data_length);
    }
    return sys_shm_unmap(call->handle) < 0
        ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
}

