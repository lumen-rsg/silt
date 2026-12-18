#include "initd_app_internal.h"

static int read_namespace_handle_path_at(uint32_t namespace_handle,
                                         const char* path, uint64_t offset,
                                         const char* expected) {
    if (!namespace_handle) return -1;
    size_t path_length = strlen(path);
    size_t expected_length = strlen(expected);
    if (path_length > 32 || expected_length > 64) return -1;
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + 32] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .requested_rights = HANDLE_RIGHT_READ_DATA
            | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult opened = sys_service_call(
        namespace_handle, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        (uint32_t)(sizeof(*resolve) + path_length),
        NEVA_DEADLINE_INFINITE);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;

    uint32_t shm = sys_shm_create(4096);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    uint32_t transfer = shm ? sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaRemoteFileInfoV1 info;
    NevaFileIoV1 io = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(io),
        .data_region_handle = transfer,
        .offset = offset,
        .data_length = (uint32_t)expected_length,
        .expected_change_generation = 1,
    };
    NevaStatus query = sys_service_call(
        opened.handle, REMOTE_FILE_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE).status;
    NevaServiceResult read = query == NEVA_STATUS_OK && transfer
        && mapping && mapping != (void*)-1
        ? sys_service_call(
              opened.handle, REMOTE_FILE_RPC_READ_AT,
              (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
              NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
    (void)sys_handle_close(transfer);
    int valid = read.status == NEVA_STATUS_OK
        && info.magic == NEVA_FILE_INFO_MAGIC
        && info.version == NEVA_FILESYSTEM_ABI_VERSION
        && info.size == sizeof(info)
        && offset <= info.byte_size
        && expected_length <= info.byte_size - offset
        && memcmp(mapping, expected, expected_length) == 0;
    (void)sys_handle_close(opened.handle);
    if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    return valid ? 0 : -1;
}

static int read_namespace_handle_path(uint32_t namespace_handle,
                                      const char* path,
                                      const char* expected) {
    return read_namespace_handle_path_at(
        namespace_handle, path, 0, expected);
}

static NevaStatus namespace_resolve_status(uint32_t namespace_handle,
                                           const char* path,
                                           uint32_t rights) {
    size_t path_length = strlen(path);
    if (!namespace_handle || path_length == 0 || path_length > 32) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + 32] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult result = sys_service_call(
        namespace_handle, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*resolve) + path_length, NEVA_DEADLINE_INFINITE);
    if (result.handle) (void)sys_handle_close(result.handle);
    return result.status;
}

int initd_read_namespace_path(const char* path, const char* expected) {
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    return vfsd < 0 ? -1 : read_namespace_handle_path(
        g_backend.activation_remote[vfsd], path, expected);
}

int initd_read_namespace_path_at(const char* path, uint64_t offset,
                                 const char* expected) {
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    return vfsd < 0 ? -1 : read_namespace_handle_path_at(
        g_backend.activation_remote[vfsd], path, offset, expected);
}

int initd_verify_empty_namespace_restart(void) {
    int client = init_manifest_find_unit(&g_manifest, "block-client.service");
    if (client < 0 || !g_backend.unit_namespace[client]) return -1;
    uint32_t empty = g_backend.unit_namespace[client];
    NevaNamespaceInfoV1 info;
    if (sys_service_call(
            empty, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info.namespace_id != NEVA_NAMESPACE_UNIT_VIEW_BASE
                                    + (uint32_t)client + 1U
        || info.generation != 1 || info.mount_count != 1
        || info.grant_count != 1
        || (info.rights & (HANDLE_RIGHT_CREATE | HANDLE_RIGHT_WRITE_DATA))
               != (HANDLE_RIGHT_CREATE | HANDLE_RIGHT_WRITE_DATA)) {
        return -1;
    }
    static const char path[] = "nevfs/test.txt";
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_READ_DATA,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, sizeof(path) - 1U);
    NevaServiceResult opened = sys_service_call(
        empty, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    if (opened.handle) (void)sys_handle_close(opened.handle);
    return opened.status == NEVA_STATUS_NOT_FOUND && !opened.handle
            && sys_service_call(
                   empty, NAMESPACE_RPC_REPLACE_MOUNTS, 0, 0, 0, 0,
                   NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_ACCESS_DENIED
        ? 0 : -1;
}

int initd_verify_system_ro_namespace_restart(void) {
    int client = init_manifest_find_unit(&g_manifest, "vfs-client.service");
    if (client < 0 || !g_backend.unit_namespace[client]) return -1;
    uint32_t root = g_backend.unit_namespace[client];
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
        | HANDLE_RIGHT_METADATA_READ;
    NevaNamespaceInfoV1 info;
    if (sys_service_call(
            root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info.namespace_id != NEVA_NAMESPACE_UNIT_VIEW_BASE
                                    + (uint32_t)client + 1U
        || info.generation != 1 || info.mount_count != 3
        || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || info.root_provider_id == 0 || info.root_object_id == 0
        || read_namespace_handle_path(
               root, "/test.txt", "Hello from Neva!") < 0) {
        return -1;
    }
    static const char path[] = "/test.txt";
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_WRITE_DATA,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, sizeof(path) - 1U);
    NevaServiceResult denied = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    if (denied.handle) (void)sys_handle_close(denied.handle);
    return denied.status == NEVA_STATUS_ACCESS_DENIED && !denied.handle
        ? 0 : -1;
}

int initd_verify_account_namespace_restart(void) {
    int auth = init_manifest_find_unit(&g_manifest, "auth.service");
    if (auth < 0 || !g_backend.unit_namespace[auth]) return -1;
    uint32_t root = g_backend.unit_namespace[auth];
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ;
    NevaNamespaceInfoV1 info;
    if (sys_service_call(
            root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK
        || info.namespace_id != NEVA_NAMESPACE_UNIT_VIEW_BASE
                                    + (uint32_t)auth + 1U
        || info.generation != 1 || info.mount_count != 2
        || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || info.root_provider_id == 0 || info.root_object_id == 0
        || read_namespace_handle_path(root, "/etc/passwd", "root:x:") < 0) {
        return -1;
    }
    static const char path[] = "/etc/passwd";
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path) - 1U] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = sizeof(path) - 1U,
        .requested_rights = HANDLE_RIGHT_WRITE_DATA,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, sizeof(path) - 1U);
    NevaServiceResult denied = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(payload), NEVA_DEADLINE_INFINITE);
    if (denied.handle) (void)sys_handle_close(denied.handle);
    return denied.status == NEVA_STATUS_ACCESS_DENIED && !denied.handle
            && namespace_resolve_status(
                   root, "/tmp/b6.tmp", HANDLE_RIGHT_READ_DATA)
                   == NEVA_STATUS_NOT_FOUND
        ? 0 : -1;
}

int initd_verify_auth_account_consumer(void) {
    int auth = init_manifest_find_unit(&g_manifest, "auth.service");
    if (auth < 0 || !g_backend.activation_remote[auth]
        || g_supervisor.units[auth].state != INIT_STATE_READY) {
        return -1;
    }
    NevaServiceResult resolved = sys_service_call(
        g_backend.activation_remote[auth], SERVICE_ACTIVATION_RPC_RESOLVE,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) return -1;

    static const char request[] = "root\0not-the-password";
    uint32_t token = 0;
    uint64_t result = sys_ipc_call_buf_handle(
        resolved.handle, AUTH_LOGIN, request, sizeof(request),
        0, 0, &token);
    if (token) (void)sys_handle_close(token);
    (void)sys_handle_close(resolved.handle);
    return result == (uint64_t)-1 && token == 0 ? 0 : -1;
}
