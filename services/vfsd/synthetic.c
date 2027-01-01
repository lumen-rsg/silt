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

static uint32_t format_synthetic_content(int is_self, int is_statm,
                                         uint32_t caller_pid,
                                         char content[48]) {
    if (is_self) {
        content[0] = 'p';
        content[1] = 'i';
        content[2] = 'd';
        content[3] = '=';
        uint32_t len = 4U + append_uint(content + 4, caller_pid);
        content[len++] = '\n';
        return len;
    }
    if (is_statm) {
        static const char statm_line[] = "8192 4096 256 128 0 3840 0\n";
        uint32_t len = (uint32_t)(sizeof(statm_line) - 1U);
        memcpy(content, statm_line, len);
        return len;
    }
    return 0U;
}

static uint32_t uint_decimal_len(uint32_t value) {
    uint32_t digits = 1U;
    while (value >= 10U) {
        value /= 10U;
        digits++;
    }
    return digits;
}

int64_t vfsd_serve_synthetic_file(const NevaServiceInvocation* call) {
    int is_null = call->object_id == VFSD_SYNTH_DEV_NULL;
    int is_self = call->object_id == VFSD_SYNTH_PROC_SELF;
    int is_statm = call->object_id == VFSD_SYNTH_PROC_STATM;
    if (!is_null && !is_self && !is_statm) return NEVA_STATUS_STALE;

    if (call->method == REMOTE_FILE_RPC_READLINK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    uint32_t caller_tgid = vfsd_caller_tgid(call);
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        static const char statm_line[] = "8192 4096 256 128 0 3840 0\n";
        uint32_t content_length = is_null ? 0U
            : is_self ? (5U + uint_decimal_len(caller_tgid))
                      : (uint32_t)(sizeof(statm_line) - 1U);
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
            .byte_size = content_length,
            .change_generation = 1,
            .mode = is_null ? (0020000U | 0666U) : (0100000U | 0444U),
        };
        return NEVA_STATUS_OK;
    }
    if ((call->method == REMOTE_FILE_RPC_READ_AT
         || call->method == REMOTE_FILE_RPC_WRITE_AT)
        && call->payload_length >= sizeof(NevaFileIoV1)) {
        NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
        int is_inline = (call->handle == NEVA_INVALID_HANDLE
                         && io->flags == VFSD_FILE_IO_FLAG_INLINE);
        if (io->magic != NEVA_FILE_IO_MAGIC
            || io->version != NEVA_FILESYSTEM_ABI_VERSION
            || io->size != sizeof(*io) || io->reserved != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (is_inline) {
            if (io->data_region_handle != 0U
                || io->data_offset != sizeof(NevaFileIoV1)
                || io->data_length > VFSD_FILE_IO_INLINE_MAX
                || call->payload_length
                       != sizeof(NevaFileIoV1) + io->data_length) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
        } else {
            if (!call->handle || call->payload_length != sizeof(NevaFileIoV1)) {
                return NEVA_STATUS_NOT_SUPPORTED;
            }
            if (io->flags != 0U || io->data_offset > VFSD_TMP_IO_MAX
                || io->data_length > VFSD_TMP_IO_MAX - io->data_offset) {
                return NEVA_STATUS_INVALID_ARGUMENT;
            }
        }
        if (call->method == REMOTE_FILE_RPC_WRITE_AT) {
            return is_null ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        }
        if (is_null) {
            return NEVA_STATUS_OK;
        }
        char content[48];
        uint32_t content_length = format_synthetic_content(
            is_self, is_statm, caller_tgid, content);
        if (io->offset > content_length
            || io->data_length > content_length - io->offset) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (is_inline) {
            if (io->data_length > 0U) {
                memcpy((uint8_t*)io + sizeof(NevaFileIoV1),
                       content + io->offset, io->data_length);
            }
            return NEVA_STATUS_OK;
        }
        NevaStatus shm_status = vfsd_shm_validate(
            call->handle, io->data_offset, io->data_length, 1);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        if (io->data_length == 0U) return NEVA_STATUS_OK;
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
        memcpy(mapping + io->data_offset, content + io->offset, io->data_length);
        return sys_shm_unmap(call->handle) < 0
            ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}
