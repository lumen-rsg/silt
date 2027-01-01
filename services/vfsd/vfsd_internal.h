#pragma once

#include "libneva.h"

#include "filesystem_service.h"
#include "initd/manifest.h"
#include "shm.h"

#define INITD_CONTROL_READY 1U
#define VFSD_NAMESPACE_ID 1ULL
#define VFSD_MOUNT_MAX 5U
#define VFSD_COMPONENT_MAX 32U
#define VFSD_SYNTH_DEV_NULL 0xD001ULL
#define VFSD_SYNTH_PROC_SELF 0xE001ULL
#define VFSD_SYNTH_PROC_STATM 0xE002ULL
#define VFSD_MANIFEST_BUFFER_SIZE (128U * 1024U)
#define VFSD_TMP_DIRECTORY_BASE 0x100001000ULL
#define VFSD_TMP_FILE_BASE 0x100001100ULL
#define VFSD_TMP_FILE_TAG 0x2000000000000000ULL
#define VFSD_TMP_DIR_TAG 0x3000000000000000ULL
#define VFSD_TMP_FILE_TAG_MASK 0xF000000000000000ULL
#define VFSD_DELEGATED_CRED_MAGIC 0x56435244ULL
#define VFSD_BATCH_LOOKUP_MAGIC 0x56424C4BULL
#define VFSD_BATCH_HIT_SYMLINK 2U
#define VFSD_LOOKUP_META_MAGIC 0x4D44U
#define VFSD_EPOCH_SHM_REQ_MAGIC 0x56455043ULL
#define VFSD_EPOCH_PAGE_MAGIC 0x31504546U
#define VFSD_EPOCH_PAGE_VERSION 1U
#define VFSD_FILE_IO_FLAG_INLINE (1U << 0)
#define VFSD_FILE_IO_INLINE_MAX \
    (NEVA_SERVICE_PAYLOAD_MAX - (uint32_t)sizeof(NevaFileIoV1))
#define VFSD_FILE_RPC_LOCK REMOTE_FILE_RPC_LOCK
#define VFSD_FILE_LOCK_MAGIC 0x314B4C46U
#define VFSD_FILE_LOCK_SHARED 1U
#define VFSD_FILE_LOCK_EXCLUSIVE 2U
#define VFSD_FILE_LOCK_UNLOCK 3U
#define VFSD_FILE_LOCK_GETLK 4U
#define VFSD_FILE_LOCK_FLAG_NONBLOCK (1U << 0)

#define VFSD_TMP_SLOTS 256U
#define VFSD_TMP_PAGE_SIZE 4096U
#define VFSD_TMP_FILE_MAX_PAGES 1024U
#define VFSD_TMP_DATA_MAX (VFSD_TMP_FILE_MAX_PAGES * VFSD_TMP_PAGE_SIZE)
#define VFSD_TMP_IO_MAX 65536U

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

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t ns_epoch;
    uint32_t dac_epoch;
} VfsFsdEpochPageV1;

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
    uint32_t epoch_shm_handle;
    const VfsFsdEpochPageV1* epoch_page;
    uint32_t local_ns_epoch;
    uint32_t local_dac_epoch;
    uint32_t last_seen_dac_epoch;
    uint32_t root_dac_epoch;
    uint16_t root_mode;
    uint16_t root_uid;
    uint16_t root_gid;
    uint8_t root_meta_valid;
    uint8_t read_only;
    uint8_t synthetic;
    uint8_t batch_unsupported;
} VfsMount;

typedef struct {
    const uint8_t* bytes;
    uint16_t length;
} VfsComponent;

typedef struct {
    uint8_t hit;
    uint32_t comp_index;
    uint16_t target_len;
    char target[NEVA_FS_PATH_MAX];
} VfsSymlinkHit;

typedef struct {
    uint32_t rights;
    uint16_t mount_count;
    uint16_t grant_count;
    uint8_t has_nevfs_root;
} VfsUnitQueryMeta;

extern VfsMount g_mounts[VFSD_MOUNT_MAX];
extern uint32_t g_activation;
extern uint32_t g_system;
extern uint64_t g_account_root_object_id;
extern uint8_t* g_manifest_bytes;
extern InitManifest g_manifest;

uint64_t vfsd_now_sec(void);
uint64_t vfsd_uptime_ms(void);

static inline uint32_t vfsd_caller_tgid(const NevaServiceInvocation* call) {
    return (call && call->caller_tgid != 0U) ? call->caller_tgid
                                             : (call ? call->caller_pid : 0U);
}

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
    return length == 0U || memcmp(bytes, text, length) == 0;
}

static inline uint32_t vfsd_fnv1a_32(const uint8_t* data, size_t len) {
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint32_t)data[i];
        h *= 16777619U;
    }
    return h;
}

static inline uint64_t vfsd_fnv1a_64_step(uint64_t h, const uint8_t* data,
                                          size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static inline void* vfsd_mmap_anon(size_t bytes) {
    size_t aligned = (bytes + VFSD_TMP_PAGE_SIZE - 1U)
        & ~(size_t)(VFSD_TMP_PAGE_SIZE - 1U);
    if (aligned == 0U) return NULL;
    void* ptr = sys_mmap(NULL, aligned, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
                         0, 0);
    return ptr == NEVA_MAP_FAILED ? NULL : ptr;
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
NevaServiceResult vfsd_service_call(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline);
void vfsd_init_rule_index(void);
void vfsd_unit_query_meta(uint16_t unit, VfsUnitQueryMeta* out);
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
uint64_t vfsd_private_tmp_dir_object_id(uint16_t unit, uint32_t slot,
                                        uint32_t generation);
int vfsd_private_tmp_file_slot(uint64_t object_id, int* slot_out,
                               uint32_t* gen_out);
int vfsd_private_tmp_dir_slot(uint64_t object_id, int* slot_out,
                              uint32_t* gen_out);
uint32_t vfsd_private_tmp_dir_methods(uint32_t rights);
uint32_t vfsd_private_tmp_file_methods(uint32_t rights);
uint32_t vfsd_private_tmp_file_methods_ex(uint8_t kind, uint32_t rights);
NevaStatus vfsd_private_tmp_resolve_file(uint16_t unit,
                                         const uint8_t* name,
                                         uint16_t name_length,
                                         uint32_t requested_rights,
                                         uint32_t* reply_handle);
NevaStatus vfsd_private_tmp_resolve_path(
    uint16_t unit, const VfsComponent* components,
    uint32_t first, uint32_t count, uint32_t requested_rights,
    uint32_t resolve_flags, uint32_t* reply_handle, VfsSymlinkHit* sym_out);
NevaStatus vfsd_serve_private_tmp_directory(const NevaServiceInvocation* call,
                                            uint32_t* reply_handle);
int64_t vfsd_serve_private_tmp_file(const NevaServiceInvocation* call);

// synthetic.c
int64_t vfsd_serve_synthetic_file(const NevaServiceInvocation* call);
