#pragma once

#include "libneva.h"

#include "filesystem_service.h"
#include "initd/manifest.h"
#include "shm.h"

#define INITD_CONTROL_READY 1U
#define VFSD_NAMESPACE_ID 1ULL
#define VFSD_MOUNT_MAX 5U
#define VFSD_COMPONENT_MAX 16U
#define VFSD_SYNTH_DEV_NULL 0xD001ULL
#define VFSD_SYNTH_PROC_SELF 0xE001ULL
#define VFSD_SYNTH_PROC_STATM 0xE002ULL
#define VFSD_MANIFEST_BUFFER_SIZE (128U * 1024U)
#define VFSD_TMP_DIRECTORY_BASE 0x100001000ULL
#define VFSD_TMP_FILE_BASE 0x100001100ULL
#define VFSD_TMP_FILE_TAG 0x2000000000000000ULL
#define VFSD_TMP_FILE_TAG_MASK 0xF000000000000000ULL
#define VFSD_DELEGATED_CRED_MAGIC 0x56435244ULL
#define VFSD_BATCH_LOOKUP_MAGIC 0x56424C4BULL
#define VFSD_FILE_RPC_LOCK 9U
#define VFSD_FILE_LOCK_MAGIC 0x314B4C46U
#define VFSD_FILE_LOCK_SHARED 1U
#define VFSD_FILE_LOCK_EXCLUSIVE 2U
#define VFSD_FILE_LOCK_UNLOCK 3U
#define VFSD_FILE_LOCK_GETLK 4U
#define VFSD_FILE_LOCK_FLAG_NONBLOCK (1U << 0)
#define VFSD_TMP_DATA_MAX 32768U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t op;
    uint32_t flags;
    uint64_t start;
    uint64_t length;
    uint32_t holder_pid;
    uint32_t holder_op;
} VfsdFileLockReqV1;
#define VFSD_TMP_SLOTS 4U
#define VFSD_SYSTEM_RO_RIGHTS \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_EXECUTE_MAP | HANDLE_RIGHT_METADATA_READ)
#define VFSD_SYSTEM_RO_REQUEST_RIGHTS \
    (VFSD_SYSTEM_RO_RIGHTS | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER \
     | HANDLE_RIGHT_INSPECT)
#define VFSD_ACCOUNT_RO_RIGHTS \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_METADATA_READ)
#define VFSD_ACCOUNT_RO_REQUEST_RIGHTS \
    (VFSD_ACCOUNT_RO_RIGHTS | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER \
     | HANDLE_RIGHT_INSPECT)
#define VFSD_WRITABLE_RIGHTS \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE \
     | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_METADATA_READ \
     | HANDLE_RIGHT_METADATA_WRITE)
#define VFSD_REQUEST_META_RIGHTS \
    (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC \
     | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT)
#define VFSD_NAMESPACE_RIGHTS_MASK \
    (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE \
     | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_EXECUTE_MAP \
     | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE \
     | HANDLE_RIGHT_MOUNT_ADMIN)

typedef struct {
    const char* name;
    uint16_t name_length;
    uint32_t provider;
    uint64_t provider_id;
    uint64_t root_object_id;
    uint32_t cached_root;
    uint8_t synthetic;
    uint8_t batch_unsupported;
} VfsMount;

typedef struct {
    const uint8_t* bytes;
    uint16_t length;
} VfsComponent;

typedef struct {
    uint8_t present;
    uint8_t name_length;
    uint16_t data_length;
    uint16_t mode;
    uint32_t generation;
    uint32_t change_generation;
    uint64_t mtime_sec;
    char name[NEVA_FS_COMPONENT_MAX];
    uint8_t data[VFSD_TMP_DATA_MAX];
} VfsPrivateTmp;

extern VfsMount g_mounts[VFSD_MOUNT_MAX];
extern uint32_t g_activation;
extern uint32_t g_system;
extern uint64_t g_account_root_object_id;
extern uint8_t g_manifest_bytes[VFSD_MANIFEST_BUFFER_SIZE];
extern InitManifest g_manifest;
extern VfsPrivateTmp g_private_tmp[INITD_MAX_UNITS][VFSD_TMP_SLOTS];

uint64_t vfsd_now_sec(void);

static inline int unit_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_UNIT_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_UNIT_VIEW_BASE
                            + NEVA_NAMESPACE_UNIT_VIEW_COUNT;
}

static inline uint16_t namespace_unit(uint64_t object_id) {
    return (uint16_t)(object_id - NEVA_NAMESPACE_UNIT_VIEW_BASE - 1U);
}

static inline int empty_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_EMPTY_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_EMPTY_VIEW_BASE
                            + NEVA_NAMESPACE_EMPTY_VIEW_COUNT;
}

static inline int system_ro_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_SYSTEM_RO_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_SYSTEM_RO_VIEW_BASE
                            + NEVA_NAMESPACE_SYSTEM_RO_VIEW_COUNT;
}

static inline int account_ro_namespace_id(uint64_t object_id) {
    return object_id > NEVA_NAMESPACE_ACCOUNT_RO_VIEW_BASE
        && object_id <= NEVA_NAMESPACE_ACCOUNT_RO_VIEW_BASE
                            + NEVA_NAMESPACE_ACCOUNT_RO_VIEW_COUNT;
}

static inline int bytes_equal(const uint8_t* bytes, const char* text,
                              size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (bytes[i] != (uint8_t)text[i]) return 0;
    }
    return 1;
}

static inline NevaStatus vfsd_shm_validate(uint32_t handle, uint64_t offset,
                                           uint64_t length, int require_write) {
    if (handle == NEVA_INVALID_HANDLE) return NEVA_STATUS_BAD_HANDLE;
    NevaShmInfoV1 info = { 0 };
    NevaStatus q = (NevaStatus)(int64_t)sys_rpc5(
        handle, SHM_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, sizeof(info), handle);
    if (q != NEVA_STATUS_OK) return NEVA_STATUS_BAD_HANDLE;
    if (info.magic != NEVA_SHM_INFO_MAGIC
        || info.version != NEVA_SHM_ABI_VERSION
        || info.size != sizeof(info)) {
        return NEVA_STATUS_BAD_STATE;
    }
    uint32_t need = require_write ? HANDLE_RIGHT_WRITE : HANDLE_RIGHT_READ;
    if ((info.rights & need) == 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (offset > info.byte_size || length > info.byte_size - offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    return NEVA_STATUS_OK;
}

// main.c
uint32_t vfsd_mint_object(uint32_t type, uint64_t interface_id,
                          uint64_t object_id, uint32_t methods);

// resolve.c
void vfsd_init_rule_index(void);
int vfsd_provider_probe(VfsMount* mount);
int vfsd_split_path(const NevaFsResolveV1* request, uint32_t payload_length,
                    VfsComponent components[VFSD_COMPONENT_MAX],
                    uint32_t* component_count);
int vfsd_probe_account_root(void);
NevaStatus vfsd_resolve_path(const NevaFsResolveV1* request,
                             uint32_t payload_length,
                             uint16_t caller_euid, uint16_t caller_egid,
                             uint32_t* reply_handle);
NevaStatus vfsd_resolve_system_ro(const NevaFsResolveV1* request,
                                  uint32_t payload_length,
                                  uint16_t caller_euid, uint16_t caller_egid,
                                  uint32_t* reply_handle);
NevaStatus vfsd_resolve_account_ro(const NevaFsResolveV1* request,
                                   uint32_t payload_length,
                                   uint16_t caller_euid, uint16_t caller_egid,
                                   uint32_t* reply_handle);
NevaStatus vfsd_resolve_unit_namespace(uint16_t unit_index,
                                       const NevaFsResolveV1* request,
                                       uint32_t payload_length,
                                       uint16_t caller_euid,
                                       uint16_t caller_egid,
                                       uint32_t* reply_handle);

// namespace.c
NevaStatus vfsd_serve_namespace(const NevaServiceInvocation* call,
                                uint32_t* reply_handle);

// private_tmp.c
uint64_t vfsd_private_tmp_file_object_id(uint16_t unit, uint32_t slot,
                                         uint32_t generation);
int vfsd_private_tmp_file_slot(uint64_t object_id, int* slot_out,
                               uint32_t* gen_out);
uint32_t vfsd_private_tmp_dir_methods(uint32_t rights);
uint32_t vfsd_private_tmp_file_methods(uint32_t rights);
NevaStatus vfsd_serve_private_tmp_directory(const NevaServiceInvocation* call,
                                            uint32_t* reply_handle);
NevaStatus vfsd_serve_private_tmp_file(const NevaServiceInvocation* call);

// synthetic.c
NevaStatus vfsd_serve_synthetic_file(const NevaServiceInvocation* call);
