#pragma once

#include <stddef.h>
#include <stdint.h>

#define SILT_EXEC_INFO_MAGIC 0x31495853U // "SXI1"
#define SILT_EXEC_INFO_VERSION 3U
#define SILT_EXEC_DYN_FLAG_PRESENT (1U << 0)
#define SILT_EXEC_DYN_FLAG_NO_POSIX_STATE (1U << 1)
#define SILT_EXEC_DYN_FLAG_LINUX_FD_FLAGS (1U << 2)
#define SILT_EXEC_DYN_FLAG_SECURE (1U << 3)
#define SILT_EXEC_ENVIRONMENT_MAX 64U
#define SILT_EXEC_DESCRIPTOR_MAX 32U
#define SILT_EXEC_DESCRIPTION_MAX 32U
#define SILT_EXEC_STRING_BYTES_MIN 2048U
#define SILT_EXEC_STRING_BYTES 2512U


typedef struct {
    uint16_t offset;
    uint16_t length;
} SiltExecStringV2;

typedef struct {
    uint8_t descriptor;
    uint8_t description;
    uint8_t flags;
    uint8_t reserved;
} SiltExecDescriptorV2;

typedef struct {
    uint8_t identifier;
    uint8_t kind;
    uint8_t reserved_pipe;
    uint8_t reserved0;
    uint32_t handle;
    uint32_t rights;
    int32_t status_flags;
    uint64_t offset;
    uint16_t path_offset;
    uint16_t path_length;
    uint32_t aux_handle;
} SiltExecDescriptionV2;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t total_size;
    uint16_t environment_count;
    uint16_t descriptor_count;
    uint16_t description_count;
    uint16_t reserved_pipe_count;
    uint16_t string_bytes;
    uint16_t creation_mask;
    uint32_t dyn_exec_vmo;
    uint32_t dyn_flags;
    SiltExecStringV2 working_directory;
    SiltExecStringV2 environment[SILT_EXEC_ENVIRONMENT_MAX];
    SiltExecDescriptorV2 descriptors[SILT_EXEC_DESCRIPTOR_MAX];
    SiltExecDescriptionV2 descriptions[SILT_EXEC_DESCRIPTION_MAX];
    char strings[SILT_EXEC_STRING_BYTES];
} SiltExecInfoV3;

_Static_assert(sizeof(SiltExecInfoV3) <= 4096U,
               "Silt exec handoff must fit one Neva page");

static inline int silt_exec_info_v3_valid(const SiltExecInfoV3* info) {
    if (!info || info->magic != SILT_EXEC_INFO_MAGIC
        || info->version != SILT_EXEC_INFO_VERSION) {
        return 0;
    }
    size_t header_bytes = offsetof(SiltExecInfoV3, strings);
    if ((size_t)info->total_size < header_bytes + SILT_EXEC_STRING_BYTES_MIN
        || (size_t)info->total_size > sizeof(SiltExecInfoV3)) {
        return 0;
    }
    return (size_t)info->string_bytes <= (size_t)info->total_size - header_bytes;
}

static inline int silt_exec_string_append(SiltExecInfoV3* info,
                                          const char* value, size_t length,
                                          uint16_t* offset_out) {
    if (!info || !value || !offset_out || length > UINT16_MAX
        || info->string_bytes > SILT_EXEC_STRING_BYTES
        || length + 1U > SILT_EXEC_STRING_BYTES - info->string_bytes) {
        return -1;
    }
    uint16_t offset = info->string_bytes;
    for (size_t index = 0; index < length; index++) {
        info->strings[offset + index] = value[index];
    }
    info->strings[offset + length] = '\0';
    info->string_bytes += (uint16_t)(length + 1U);
    *offset_out = offset;
    return 0;
}
