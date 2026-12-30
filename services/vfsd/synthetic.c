#include "vfsd_internal.h"

static uint32_t append_uint(char* bytes, uint32_t value) {
    char reverse[10];
    uint32_t count = 0;
    do {
        reverse[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0);
    for (uint32_t i = 0; i < count; i++) bytes[i] = reverse[count - i - 1U];
    return count;
}

NevaStatus vfsd_serve_synthetic_file(const NevaServiceInvocation* call) {
    int is_null = call->object_id == VFSD_SYNTH_DEV_NULL;
    int is_self = call->object_id == VFSD_SYNTH_PROC_SELF;
    int is_statm = call->object_id == VFSD_SYNTH_PROC_STATM;
    if (!is_null && !is_self && !is_statm) return NEVA_STATUS_STALE;
    char content[48] = "pid=";
    uint32_t content_length = 0;
    if (is_self) {
        content_length = 4U + append_uint(content + 4, call->caller_pid);
        content[content_length++] = '\n';
    } else if (is_statm) {
        static const char statm_line[] = "8192 4096 256 128 0 3840 0\n";
        content_length = (uint32_t)(sizeof(statm_line) - 1U);
        memcpy(content, statm_line, content_length);
    }
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = is_null ? 0xD000U : 0xE000U,
            .object_id = call->object_id,
            .object_generation = 1,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ
                | (is_null ? HANDLE_RIGHT_WRITE_DATA : 0),
            .byte_size = is_null ? 0 : content_length,
            .change_generation = 1,
            .mode = is_null ? 0666 : 0444,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    if ((call->method == REMOTE_FILE_RPC_READ_AT
         || call->method == REMOTE_FILE_RPC_WRITE_AT)
        && call->payload_length == sizeof(NevaFileIoV1) && call->handle) {
        NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
        if (io->magic != NEVA_FILE_IO_MAGIC
            || io->version != NEVA_FILESYSTEM_ABI_VERSION
            || io->size != sizeof(*io) || io->data_offset > 4096U
            || io->data_length > 4096U - io->data_offset) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
            return is_null ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        }
        if (is_null || io->offset > content_length
            || io->data_length > content_length - io->offset) {
            return is_null ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus shm_status = vfsd_shm_validate(
            call->handle, io->data_offset, io->data_length, 1);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
        memcpy(mapping + io->data_offset, content + io->offset, io->data_length);
        return sys_shm_unmap(call->handle) < 0
            ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

