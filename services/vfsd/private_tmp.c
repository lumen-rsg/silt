#include "vfsd_internal.h"

uint32_t vfsd_private_tmp_file_methods(uint32_t rights) {
    uint32_t methods = 0;
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_READ_AT - 1U);
    }
    if ((rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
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

int vfsd_private_tmp_file_slot(uint64_t object_id, int* slot_out) {
    if (object_id <= VFSD_TMP_FILE_BASE
        || object_id > VFSD_TMP_FILE_BASE + (uint64_t)INITD_MAX_UNITS * VFSD_TMP_SLOTS) {
        return -1;
    }
    uint64_t index = object_id - VFSD_TMP_FILE_BASE - 1U;
    if (slot_out) *slot_out = (int)(index % VFSD_TMP_SLOTS);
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
                VFSD_TMP_FILE_BASE + (uint64_t)unit * VFSD_TMP_SLOTS + slot + 1U,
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
        temporary->present = 1;
        temporary->name_length = (uint8_t)request->name_length;
        temporary->data_length = 0;
        temporary->mtime_sec = vfsd_now_sec();
        temporary->mode = 0600;
        temporary->generation++;
        memcpy(temporary->name, name, request->name_length);
        *reply_handle = vfsd_mint_object(
            NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
            VFSD_TMP_FILE_BASE + (uint64_t)unit * VFSD_TMP_SLOTS
                + (uint64_t)free_slot + 1U,
            vfsd_private_tmp_file_methods(request->requested_rights));
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    for (uint32_t slot = 0; slot < VFSD_TMP_SLOTS; slot++) {
        VfsPrivateTmp* temporary = &g_private_tmp[unit][slot];
        if (!temporary->present || request->name_length != temporary->name_length
            || !bytes_equal(name, temporary->name, request->name_length)) {
            continue;
        }
        uint32_t next_gen = temporary->generation + 1U;
        memset(temporary, 0, sizeof(*temporary));
        temporary->generation = next_gen;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_FOUND;
}

NevaStatus vfsd_serve_private_tmp_file(const NevaServiceInvocation* call) {
    int slot = 0;
    int unit = vfsd_private_tmp_file_slot(call->object_id, &slot);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp
        || !g_private_tmp[unit][slot].present) return NEVA_STATUS_STALE;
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
            .change_generation = temporary->generation,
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
        if (meta->expected_change_generation != temporary->generation) {
            return NEVA_STATUS_STALE;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            temporary->mode = (uint16_t)(meta->mode & 0777U);
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MTIME) != 0) {
            temporary->mtime_sec = meta->mtime_sec;
        }
        temporary->generation++;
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
        }
        temporary->data_length = (uint16_t)resize->byte_size;
        temporary->mtime_sec = vfsd_now_sec();
        temporary->generation++;
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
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
    uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
        memcpy(temporary->data + io->offset, mapping + io->data_offset,
               io->data_length);
        if (io->offset + io->data_length > temporary->data_length) {
            temporary->data_length = (uint16_t)(io->offset + io->data_length);
        }
        temporary->mtime_sec = vfsd_now_sec();
        temporary->generation++;
    } else {
        memcpy(mapping + io->data_offset, temporary->data + io->offset,
               io->data_length);
    }
    return sys_shm_unmap(call->handle) < 0
        ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
}

