#include "fd_internal.h"
#include "../cwd-copy.h"
#include "../path-normalize.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int silt_fd_status_errno(NevaStatus status) {
    switch (status) {
        case NEVA_STATUS_INVALID_ARGUMENT: return EINVAL;
        case NEVA_STATUS_NO_MEMORY:
        case NEVA_STATUS_QUOTA_EXCEEDED:
        case NEVA_STATUS_LIMIT_REACHED: return ENOMEM;
        case NEVA_STATUS_BAD_HANDLE: return EBADF;
        case NEVA_STATUS_ACCESS_DENIED: return EACCES;
        case NEVA_STATUS_ALREADY_EXISTS: return EEXIST;
        case NEVA_STATUS_NOT_FOUND:
        case NEVA_STATUS_STALE: return ENOENT;
        case NEVA_STATUS_NOT_SUPPORTED: return ENOSYS;
        case NEVA_STATUS_OVERFLOW: return EOVERFLOW;
        case NEVA_STATUS_FAULT: return EFAULT;
        case NEVA_STATUS_IO:
        case NEVA_STATUS_PEER_CLOSED:
        case NEVA_STATUS_PEER_RESTARTED:
        case NEVA_STATUS_BAD_STATE: return EIO;
        default: return EIO;
    }
}

uint32_t silt_fd_root_handle(void) {
    static uint32_t g_fs_root;
    if (g_fs_root) return g_fs_root;
    NevaStartupHandleV1 record;
    if (neva_startup_find("fs.root", &record) == NEVA_STATUS_OK
        && record.object_type == NEVA_OBJECT_TYPE_NAMESPACE_VIEW) {
        g_fs_root = record.handle;
    }
    return g_fs_root;
}

int silt_fd_normalize_path(const char* path, char output[NEVA_FS_PATH_MAX + 1U]) {
    return silt_normalize_path(g_silt_cwd, path, output);
}

NevaServiceResult silt_fd_resolve_path(const char* path, uint32_t flags,
                                       uint32_t rights) {
    uint32_t root = silt_fd_root_handle();
    size_t length = strlen(path);
    if (!root || length == 0 || length > NEVA_FS_PATH_MAX) {
        return (NevaServiceResult){ .status = NEVA_STATUS_NOT_FOUND };
    }
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX] = { 0 };
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = (uint16_t)length,
        .resolve_flags = flags,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, length);
    return sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*request) + (uint32_t)length, NEVA_DEADLINE_INFINITE);
}

int silt_fd_resolve_at_path(int directory, const char* path,
                            char normalized[NEVA_FS_PATH_MAX + 1U]) {
    silt_fd_initialize();
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    if (!*path) {
        errno = ENOENT;
        return -1;
    }
    char source[NEVA_FS_PATH_MAX + 1U];
    if (path[0] == '/') {
        if (strlen(path) > NEVA_FS_PATH_MAX) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(source, path);
    } else if (directory == AT_FDCWD) {
        if (strlen(g_silt_cwd) + strlen(path) + 2U > sizeof(source)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(source, g_silt_cwd);
        if (strcmp(source, "/") != 0) strcat(source, "/");
        strcat(source, path);
    } else {
        SiltOpenDescription* description = silt_fd_get(directory);
        if (!description) return -1;
        if (description->kind != SILT_DESCRIPTION_DIRECTORY) {
            errno = ENOTDIR;
            return -1;
        }
        if (strlen(description->path) + strlen(path) + 2U > sizeof(source)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(source, description->path);
        if (strcmp(source, "/") != 0) strcat(source, "/");
        strcat(source, path);
    }
    return silt_fd_normalize_path(source, normalized);
}

int silt_fd_split_parent_leaf(const char* normalized,
                              char parent[NEVA_FS_PATH_MAX + 1U],
                              char leaf[NEVA_FS_COMPONENT_MAX + 1U]) {
    strcpy(parent, normalized);
    char* slash = strrchr(parent, '/');
    const char* name = slash ? slash + 1 : parent;
    size_t name_length = strlen(name);
    if (name_length == 0 || name_length > NEVA_FS_COMPONENT_MAX) {
        errno = name_length == 0 ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    strcpy(leaf, name);
    if (slash == parent) parent[1] = '\0';
    else if (slash) *slash = '\0';
    else strcpy(parent, g_silt_cwd);
    return 0;
}

static int executable_header(uint32_t file, char header[SILT_SHEBANG_BYTES]) {
    NevaRemoteFileInfoV1 info = { 0 };
    NevaServiceResult query = sys_service_call(file, REMOTE_FILE_RPC_QUERY,
        (uintptr_t)&info, 0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
    if (query.status != NEVA_STATUS_OK) { errno = silt_fd_status_errno(query.status); return -1; }
    if (info.magic != NEVA_FILE_INFO_MAGIC || info.version != NEVA_FILESYSTEM_ABI_VERSION
        || info.size != sizeof(info)) { errno = ENOEXEC; return -1; }
    // Resolution may attenuate unsupported rights rather than reject the whole
    // request. Reading a script alone does not authorize executing it.
    if (!(info.rights & HANDLE_RIGHT_EXECUTE_MAP) || !(info.mode & 0111U)) {
        errno = EACCES;
        return -1;
    }
    uint32_t count = info.byte_size < SILT_SHEBANG_BYTES ? (uint32_t)info.byte_size : SILT_SHEBANG_BYTES;
    memset(header, 0, SILT_SHEBANG_BYTES);
    if (!count) { errno = ENOEXEC; return -1; }
    // Fast path: inline small read directly in the service call payload (no SHM setup).
    _Alignas(8) uint8_t inline_buf[sizeof(NevaFileIoV1) + SILT_SHEBANG_BYTES];
    NevaFileIoV1* inline_req = (NevaFileIoV1*)inline_buf;
    *inline_req = (NevaFileIoV1){
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*inline_req),
        .data_offset = sizeof(*inline_req),
        .data_length = count,
        .flags = SILT_FILE_IO_FLAG_INLINE,
        .expected_change_generation = info.change_generation,
        .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
    };
    NevaServiceResult inline_res = sys_service_call(
        file, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)inline_buf,
        0, 0, (uint32_t)(sizeof(*inline_req) + count), NEVA_DEADLINE_INFINITE);
    if (inline_res.status == NEVA_STATUS_OK) {
        memcpy(header, inline_buf + sizeof(*inline_req), count);
        return 0;
    }
    if (inline_res.status != NEVA_STATUS_NOT_SUPPORTED
        && inline_res.status != NEVA_STATUS_INVALID_ARGUMENT) {
        errno = silt_fd_status_errno(inline_res.status);
        return -1;
    }
    uint32_t shm = sys_shm_create(SILT_IO_BYTES);
    void* mapping = shm ? sys_shm_map(shm) : (void*)-1;
    uint32_t transfer = mapping != (void*)-1 ? sys_handle_dup(shm,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaFileIoV1 request = {
        .magic = NEVA_FILE_IO_MAGIC, .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(request), .data_region_handle = transfer, .data_length = count,
        .expected_change_generation = info.change_generation,
        .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
    };
    NevaServiceResult result = transfer ? sys_service_call(file, REMOTE_FILE_RPC_READ_AT,
        (uintptr_t)&request, 0, transfer, sizeof(request), NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_NO_MEMORY };
    if (result.status == NEVA_STATUS_OK) memcpy(header, mapping, count);
    if (transfer) (void)sys_handle_close(transfer);
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    if (result.status != NEVA_STATUS_OK) { errno = silt_fd_status_errno(result.status); return -1; }
    return 0;
}

uint32_t silt_resolve_executable(const char* path, char header[SILT_SHEBANG_BYTES]) {
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(path, normalized) < 0) return NEVA_INVALID_HANDLE;
    NevaServiceResult file = silt_fd_resolve_path(
        normalized, 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ);
    if (file.status != NEVA_STATUS_OK || !file.handle) {
        errno = silt_fd_status_errno(file.status);
        return NEVA_INVALID_HANDLE;
    }
    // Read through the same execute-authorized file before allocating a pager
    // binding. Scripts must not consume the provider's finite ELF cache.
    if (executable_header(file.handle, header) < 0) {
        (void)sys_handle_close(file.handle);
        return NEVA_INVALID_HANDLE;
    }
    if (memcmp(header, "\177ELF", 4) != 0) {
        (void)sys_handle_close(file.handle);
        errno = ENOEXEC;
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult pager = sys_service_call(
        file.handle, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(file.handle);
    if (pager.status != NEVA_STATUS_OK || !pager.handle) {
        errno = silt_fd_status_errno(pager.status);
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult executable = sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(pager.handle);
    if (executable.status != NEVA_STATUS_OK || !executable.handle) {
        errno = silt_fd_status_errno(executable.status);
        return NEVA_INVALID_HANDLE;
    }
    if (neva_prepare_exec_vmo(executable.handle) < 0
        || sys_handle_set_flags(executable.handle, HANDLE_FLAG_CLOEXEC)
               != NEVA_STATUS_OK) {
        (void)sys_handle_close(executable.handle);
        errno = ENOEXEC;
        return NEVA_INVALID_HANDLE;
    }
    return executable.handle;
}

char* getcwd(char* buffer, size_t size) {
    return silt_copy_cwd(g_silt_cwd, buffer, size);
}

int chdir(const char* path) {
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(path, normalized) < 0) return -1;
    if (strcmp(normalized, "/") == 0) {
        strcpy(g_silt_cwd, normalized);
        return 0;
    }
    NevaServiceResult result = silt_fd_resolve_path(
        normalized, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ);
    if (result.status != NEVA_STATUS_OK || !result.handle) {
        errno = silt_fd_status_errno(result.status);
        return -1;
    }
    NevaDirectoryInfoV1 info = { 0 };
    NevaServiceResult queried = sys_service_call(result.handle, DIRECTORY_RPC_QUERY,
        (uintptr_t)&info, 0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(result.handle);
    if (queried.status != NEVA_STATUS_OK || info.magic != NEVA_DIRECTORY_INFO_MAGIC
        || info.version != NEVA_FILESYSTEM_ABI_VERSION || info.size != sizeof(info)) {
        errno = queried.status != NEVA_STATUS_OK ? silt_fd_status_errno(queried.status) : ENOTDIR;
        return -1;
    }
    strcpy(g_silt_cwd, normalized);
    return 0;
}

int fchdir(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (description->kind != SILT_DESCRIPTION_DIRECTORY) {
        errno = ENOTDIR;
        return -1;
    }
    return chdir(description->path);
}

char* realpath(const char* path, char* resolved_path) {
    silt_fd_initialize();
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(path, normalized) < 0) return NULL;
    struct stat st;
    if (stat(normalized, &st) < 0) return NULL;
    size_t len = strlen(normalized);
    char* out = resolved_path ? resolved_path : malloc(len + 1U);
    if (!out) {
        errno = ENOMEM;
        return NULL;
    }
    memcpy(out, normalized, len + 1U);
    return out;
}
