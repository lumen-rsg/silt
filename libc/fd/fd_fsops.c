#include "fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

NevaServiceResult silt_fd_mutate_path(const char* path, uint32_t rights,
                                      mode_t mode, uint32_t kind, uint32_t method) {
    char parent[NEVA_FS_PATH_MAX + 1U];
    strcpy(parent, path);
    char* slash = strrchr(parent, '/');
    const char* name = slash ? slash + 1 : parent;
    size_t name_length = strlen(name);
    if (name_length == 0 || name_length > NEVA_FS_COMPONENT_MAX) {
        return (NevaServiceResult){ .status = NEVA_STATUS_INVALID_ARGUMENT };
    }
    char leaf[NEVA_FS_COMPONENT_MAX + 1U];
    strcpy(leaf, name);
    if (slash == parent) parent[1] = '\0';
    else if (slash) *slash = '\0';
    else strcpy(parent, g_silt_cwd);
    if (strcmp(parent, "/") == 0) {
        return (NevaServiceResult){ .status = NEVA_STATUS_ACCESS_DENIED };
    }
    NevaServiceResult directory = silt_fd_resolve_path(
        parent, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
            | (method == DIRECTORY_RPC_CREATE ? HANDLE_RIGHT_CREATE : HANDLE_RIGHT_REMOVE));
    if (directory.status != NEVA_STATUS_OK || !directory.handle) return directory;
    NevaDirectoryInfoV1 info;
    NevaServiceResult queried = sys_service_call(
        directory.handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&info,
        0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
    if (queried.status != NEVA_STATUS_OK) {
        (void)sys_handle_close(directory.handle);
        return queried;
    }
    _Alignas(8) uint8_t payload[sizeof(NevaFsMutationV1) + NEVA_FS_COMPONENT_MAX] = { 0 };
    NevaFsMutationV1* request = (NevaFsMutationV1*)payload;
    *request = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .name_offset = sizeof(*request),
        .name_length = (uint16_t)name_length,
        .kind = kind,
        .flags = (method == DIRECTORY_RPC_CREATE) ? NEVA_MUTATION_FLAG_SET_OWNER : 0U,
        .requested_rights = rights,
        .mode = mode & 0777U & ~(uint32_t)silt_creation_mask(),
        .expected_directory_generation = info.directory_generation,
        .owner_uid = (method == DIRECTORY_RPC_CREATE) ? (uint16_t)neva_geteuid() : 0U,
        .owner_gid = (method == DIRECTORY_RPC_CREATE) ? (uint16_t)neva_getegid() : 0U,
    };
    memcpy(payload + sizeof(*request), leaf, name_length);
    NevaServiceResult created = sys_service_call(
        directory.handle, method, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*request) + (uint32_t)name_length,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(directory.handle);
    return created;
}

static int path_mutation(const char* path, mode_t mode, uint32_t kind, uint32_t method) {
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(path, normalized) < 0) return -1;
    if (method == DIRECTORY_RPC_REMOVE) {
        struct stat info;
        if (stat(normalized, &info) < 0) return -1;
        if (kind == NEVA_FS_KIND_DIRECTORY && !S_ISDIR(info.st_mode)) { errno = ENOTDIR; return -1; }
        if (kind == NEVA_FS_KIND_FILE && S_ISDIR(info.st_mode)) { errno = EISDIR; return -1; }
    }
    NevaServiceResult result = silt_fd_mutate_path(normalized, HANDLE_RIGHT_METADATA_READ,
                                                   mode, kind, method);
    if (result.handle) (void)sys_handle_close(result.handle);
    if (result.status != NEVA_STATUS_OK) {
        errno = kind == NEVA_FS_KIND_DIRECTORY && method == DIRECTORY_RPC_REMOVE
            && result.status == NEVA_STATUS_BUSY ? ENOTEMPTY : silt_fd_status_errno(result.status);
        return -1;
    }
    return 0;
}

int mkdir(const char* path, mode_t mode) {
    return path_mutation(path, mode, NEVA_FS_KIND_DIRECTORY, DIRECTORY_RPC_CREATE);
}

int mkdirat(int directory, const char* path, mode_t mode) {
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(directory, path, normalized) < 0) return -1;
    return mkdir(normalized, mode);
}

int unlink(const char* path) {
    return path_mutation(path, 0, NEVA_FS_KIND_FILE, DIRECTORY_RPC_REMOVE);
}

int rmdir(const char* path) {
    return path_mutation(path, 0, NEVA_FS_KIND_DIRECTORY, DIRECTORY_RPC_REMOVE);
}

int unlinkat(int directory, const char* path, int flags) {
    if (flags & ~AT_REMOVEDIR) {
        errno = EINVAL;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(directory, path, normalized) < 0) return -1;
    return (flags & AT_REMOVEDIR) ? rmdir(normalized) : unlink(normalized);
}

ssize_t readlinkat(int directory, const char* path, char* buffer, size_t size) {
    (void)buffer;
    (void)size;
    struct stat st;
    if (fstatat(directory, path, &st, AT_SYMLINK_NOFOLLOW) < 0) return -1;
    errno = EINVAL;
    return -1;
}

ssize_t readlink(const char* path, char* buffer, size_t size) {
    return readlinkat(AT_FDCWD, path, buffer, size);
}

int linkat(int olddir, const char* oldpath, int newdir, const char* newpath, int flags) {
    (void)olddir; (void)oldpath; (void)newdir; (void)newpath; (void)flags;
    errno = ENOSYS;
    return -1;
}

int link(const char* target, const char* linkpath) {
    return linkat(AT_FDCWD, target, AT_FDCWD, linkpath, 0);
}

int symlinkat(const char* target, int newdir, const char* linkpath) {
    (void)target; (void)newdir; (void)linkpath;
    errno = ENOSYS;
    return -1;
}

int symlink(const char* target, const char* linkpath) {
    return symlinkat(target, AT_FDCWD, linkpath);
}

int renameat(int olddir, const char* oldpath, int newdir, const char* newpath) {
    char old_norm[NEVA_FS_PATH_MAX + 1U];
    char new_norm[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(olddir, oldpath, old_norm) < 0) return -1;
    if (silt_fd_resolve_at_path(newdir, newpath, new_norm) < 0) return -1;
    if (strcmp(old_norm, "/") == 0 || strcmp(new_norm, "/") == 0) {
        errno = EBUSY;
        return -1;
    }
    struct stat old_st;
    if (stat(old_norm, &old_st) < 0) return -1;
    struct stat new_st;
    if (stat(new_norm, &new_st) == 0) {
        if (S_ISDIR(old_st.st_mode) && !S_ISDIR(new_st.st_mode)) {
            errno = ENOTDIR;
            return -1;
        }
        if (!S_ISDIR(old_st.st_mode) && S_ISDIR(new_st.st_mode)) {
            errno = EISDIR;
            return -1;
        }
        if (old_st.st_dev == new_st.st_dev && old_st.st_ino == new_st.st_ino) {
            return 0;
        }
    } else if (errno != ENOENT) {
        return -1;
    }
    char old_parent[NEVA_FS_PATH_MAX + 1U];
    char new_parent[NEVA_FS_PATH_MAX + 1U];
    char old_leaf[NEVA_FS_COMPONENT_MAX + 1U];
    char new_leaf[NEVA_FS_COMPONENT_MAX + 1U];
    if (silt_fd_split_parent_leaf(old_norm, old_parent, old_leaf) < 0) return -1;
    if (silt_fd_split_parent_leaf(new_norm, new_parent, new_leaf) < 0) return -1;
    if (strcmp(old_parent, "/") == 0 || strcmp(new_parent, "/") == 0) {
        errno = EACCES;
        return -1;
    }
    size_t old_len = strlen(old_leaf);
    size_t new_len = strlen(new_leaf);
    if (old_len > 31U || new_len > 31U) {
        errno = ENAMETOOLONG;
        return -1;
    }
    NevaServiceResult src_res = silt_fd_resolve_path(
        old_parent, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RENAME_LINK);
    if (src_res.status != NEVA_STATUS_OK || !src_res.handle) {
        errno = silt_fd_status_errno(src_res.status);
        return -1;
    }
    NevaDirectoryInfoV1 src_info = { 0 };
    NevaServiceResult sq = sys_service_call(
        src_res.handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&src_info,
        0, 0, sizeof(src_info), NEVA_DEADLINE_INFINITE);
    if (sq.status != NEVA_STATUS_OK) {
        (void)sys_handle_close(src_res.handle);
        errno = silt_fd_status_errno(sq.status);
        return -1;
    }
    uint32_t dst_dir = 0;
    uint32_t transfer_dst = 0;
    uint32_t target_generation = src_info.directory_generation;
    if (strcmp(old_parent, new_parent) != 0) {
        NevaServiceResult dst_res = silt_fd_resolve_path(
            new_parent, NEVA_RESOLVE_FLAG_DIRECTORY,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
                | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_TRANSFER);
        if (dst_res.status != NEVA_STATUS_OK || !dst_res.handle) {
            (void)sys_handle_close(src_res.handle);
            errno = silt_fd_status_errno(dst_res.status);
            return -1;
        }
        dst_dir = dst_res.handle;
        NevaDirectoryInfoV1 dst_info = { 0 };
        NevaServiceResult dq = sys_service_call(
            dst_dir, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dst_info,
            0, 0, sizeof(dst_info), NEVA_DEADLINE_INFINITE);
        if (dq.status != NEVA_STATUS_OK) {
            (void)sys_handle_close(dst_dir);
            (void)sys_handle_close(src_res.handle);
            errno = silt_fd_status_errno(dq.status);
            return -1;
        }
        if (src_info.volume_id != dst_info.volume_id) {
            (void)sys_handle_close(dst_dir);
            (void)sys_handle_close(src_res.handle);
            errno = EXDEV;
            return -1;
        }
        target_generation = dst_info.directory_generation;
        transfer_dst = sys_handle_dup(
            dst_dir, HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!transfer_dst) {
            (void)sys_handle_close(dst_dir);
            (void)sys_handle_close(src_res.handle);
            errno = ENOMEM;
            return -1;
        }
    }
    _Alignas(8) uint8_t payload[sizeof(NevaFsRenameV1) + 64U] = { 0 };
    NevaFsRenameV1* req = (NevaFsRenameV1*)payload;
    *req = (NevaFsRenameV1){
        .magic = NEVA_RENAME_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .source_name_offset = sizeof(*req),
        .source_name_length = (uint16_t)old_len,
        .target_name_offset = (uint32_t)(sizeof(*req) + old_len),
        .target_name_length = (uint16_t)new_len,
        .source_generation = src_info.directory_generation,
        .target_generation = target_generation,
    };
    memcpy(payload + req->source_name_offset, old_leaf, old_len);
    memcpy(payload + req->target_name_offset, new_leaf, new_len);
    NevaServiceResult res = sys_service_call(
        src_res.handle, DIRECTORY_RPC_RENAME, (uint64_t)(uintptr_t)payload,
        0, transfer_dst, (uint32_t)(sizeof(*req) + old_len + new_len),
        NEVA_DEADLINE_INFINITE);
    if (transfer_dst) (void)sys_handle_close(transfer_dst);
    if (dst_dir) (void)sys_handle_close(dst_dir);
    (void)sys_handle_close(src_res.handle);
    if (res.status != NEVA_STATUS_OK) {
        errno = res.status == NEVA_STATUS_BUSY ? ENOTEMPTY : silt_fd_status_errno(res.status);
        return -1;
    }
    return 0;
}

int rename(const char* oldpath, const char* newpath) {
    return renameat(AT_FDCWD, oldpath, AT_FDCWD, newpath);
}

int mkfifoat(int directory, const char* path, mode_t mode) {
    (void)directory; (void)path; (void)mode;
    errno = ENOSYS;
    return -1;
}

int mkfifo(const char* path, mode_t mode) {
    return mkfifoat(AT_FDCWD, path, mode);
}

int mknodat(int directory, const char* path, mode_t mode, dev_t dev) {
    (void)directory; (void)path; (void)mode; (void)dev;
    errno = ENOSYS;
    return -1;
}

int mknod(const char* path, mode_t mode, dev_t dev) {
    return mknodat(AT_FDCWD, path, mode, dev);
}
