#include "fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

_Static_assert(sizeof(ino_t) == 8 && sizeof(dev_t) == 8, "Silt requires full service identities");

void silt_fd_fill_file_stat(const NevaRemoteFileInfoV1* info, struct stat* status) {
    memset(status, 0, sizeof(*status));
    status->st_ino = (ino_t)info->object_id;
    status->st_dev = (dev_t)info->volume_id;
    status->st_mode = S_IFREG | (mode_t)(info->mode & 07777U);
    status->st_nlink = 1;
    status->st_uid = info->uid;
    status->st_gid = info->gid;
    status->st_size = (off_t)info->byte_size;
}

int fstat(int descriptor, struct stat* status) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (!status) {
        errno = EFAULT;
        return -1;
    }
    memset(status, 0, sizeof(*status));
    if (description->kind == SILT_DESCRIPTION_PTY_SLAVE || description->kind == SILT_DESCRIPTION_PTY_MASTER) {
        NevaTtyMetadataV1 metadata;
        NevaStatus result = sys_service_call(description->handle,
            description->kind == SILT_DESCRIPTION_PTY_MASTER ? PTY_MASTER_RPC_GET_METADATA
                : PTY_SLAVE_RPC_GET_METADATA, (uintptr_t)&metadata, 0, 0, sizeof(metadata),
            NEVA_DEADLINE_INFINITE).status;
        if (result != NEVA_STATUS_OK) { errno = silt_fd_status_errno(result); return -1; }
        silt_fd_fill_terminal_stat(&metadata, status);
        return 0;
    }
    if (description->kind == SILT_DESCRIPTION_TTY
        || description->kind == SILT_DESCRIPTION_NULL
        || description->kind == SILT_DESCRIPTION_URANDOM
        || description->kind == SILT_DESCRIPTION_ZERO) {
        status->st_mode = S_IFCHR | 0666;
        status->st_nlink = 1;
        return 0;
    }
    if (description->kind == SILT_DESCRIPTION_DIRECTORY) {
        NevaDirectoryInfoV1 info;
        NevaServiceResult result = sys_service_call(
            description->handle, DIRECTORY_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
            NEVA_DEADLINE_INFINITE);
        if (result.status != NEVA_STATUS_OK) {
            errno = silt_fd_status_errno(result.status);
            return -1;
        }
        status->st_ino = (ino_t)info.object_id;
        status->st_dev = (dev_t)info.volume_id;
        status->st_mode = S_IFDIR | ((info.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE)
            ? (mode_t)(info.mode & 0777U)
            : (description->dir_writable ? 0755 : 0555));
        status->st_nlink = 1;
        return 0;
    }
    if (description->kind == SILT_DESCRIPTION_PIPE_READ || description->kind == SILT_DESCRIPTION_PIPE_WRITE) {
        status->st_mode = S_IFIFO | 0600;
        status->st_nlink = 1;
        return 0;
    }
    if (description->kind == SILT_DESCRIPTION_SOCKET
        || description->kind == SILT_DESCRIPTION_SOCKETPAIR
        || description->kind == SILT_DESCRIPTION_UNIX_UNBOUND
        || description->kind == SILT_DESCRIPTION_UNIX_LISTEN) {
        status->st_mode = S_IFSOCK | 0600;
        status->st_nlink = 1;
        return 0;
    }
    if (description->kind == SILT_DESCRIPTION_SHM) {
        status->st_mode = S_IFREG | 0600;
        status->st_nlink = 1;
        status->st_size = (off_t)description->aux_value;
        return 0;
    }
    NevaRemoteFileInfoV1 info;
    if (silt_fd_query_file(description->handle, &info) < 0) return -1;
    silt_fd_fill_file_stat(&info, status);
    return 0;
}

int stat(const char* path, struct stat* status) {
    if (!status) {
        errno = EFAULT;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(path, normalized) < 0) return -1;
    if (strcmp(normalized, "/") == 0) {
        memset(status, 0, sizeof(*status));
        // Device zero is synthetic. Reserve inode one for the virtual root,
        // distinct from the zero identity of synthetic character devices.
        status->st_ino = 1;
        status->st_mode = S_IFDIR | 0555;
        status->st_nlink = 1;
        return 0;
    }
    if (strncmp(normalized, "/dev/pts/", 9) == 0) {
        uint64_t identity;
        NevaTtyMetadataV1 metadata;
        if (silt_fd_pty_path_identity(normalized, &identity)
            || silt_pty_metadata(identity, &metadata)) return -1;
        silt_fd_fill_terminal_stat(&metadata, status);
        return 0;
    }
    if (strcmp(normalized, "/dev/ptmx") == 0 || strcmp(normalized, "/dev/null") == 0
        || strcmp(normalized, "/dev/tty") == 0
        || strcmp(normalized, "/dev/urandom") == 0
        || strcmp(normalized, "/dev/random") == 0
        || strcmp(normalized, "/dev/zero") == 0) {
        memset(status, 0, sizeof(*status));
        status->st_mode = S_IFCHR | 0666;
        status->st_nlink = 1;
        return 0;
    }
    // Query directories first. Both remote interfaces use method 1 and a
    // 64-byte query structure, so method-number dispatch alone cannot identify
    // the capability family safely.
    int dir_writable = 1;
    NevaServiceResult result = silt_fd_resolve_path(
        normalized, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_CREATE);
    if (result.status != NEVA_STATUS_OK || !result.handle) {
        dir_writable = 0;
        result = silt_fd_resolve_path(
            normalized, NEVA_RESOLVE_FLAG_DIRECTORY, HANDLE_RIGHT_METADATA_READ);
    }
    if (result.status == NEVA_STATUS_OK && result.handle) {
        NevaDirectoryInfoV1 info = { 0 };
        NevaServiceResult queried = sys_service_call(
            result.handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(result.handle);
        if (queried.status == NEVA_STATUS_OK && info.magic == NEVA_DIRECTORY_INFO_MAGIC
            && info.version == NEVA_FILESYSTEM_ABI_VERSION && info.size == sizeof(info)) {
            memset(status, 0, sizeof(*status));
            status->st_ino = (ino_t)info.object_id;
            status->st_dev = (dev_t)info.volume_id;
            status->st_mode = S_IFDIR | ((info.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE)
                ? (mode_t)(info.mode & 0777U)
                : (dir_writable ? 0755 : 0555));
            status->st_nlink = 1;
            return 0;
        }
    }
    result = silt_fd_resolve_path(normalized, 0, HANDLE_RIGHT_METADATA_READ);
    if (result.status != NEVA_STATUS_OK || !result.handle) {
        errno = silt_fd_status_errno(result.status);
        return -1;
    }
    NevaRemoteFileInfoV1 info;
    int queried = silt_fd_query_file(result.handle, &info);
    (void)sys_handle_close(result.handle);
    if (queried < 0) return -1;
    silt_fd_fill_file_stat(&info, status);
    return 0;
}

int lstat(const char* path, struct stat* status) {
    return stat(path, status);
}

int fstatat(int directory, const char* path, struct stat* status, int flags) {
    if (flags & ~AT_SYMLINK_NOFOLLOW) {
        errno = EINVAL;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(directory, path, normalized) < 0) return -1;
    return (flags & AT_SYMLINK_NOFOLLOW) ? lstat(normalized, status) : stat(normalized, status);
}

int faccessat(int directory, const char* path, int mode, int flags) {
    if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW)) {
        errno = EINVAL;
        return -1;
    }
    if (mode & ~(F_OK | R_OK | W_OK | X_OK)) {
        errno = EINVAL;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(directory, path, normalized) < 0) return -1;
    struct stat st;
    int rc = (flags & AT_SYMLINK_NOFOLLOW) ? lstat(normalized, &st) : stat(normalized, &st);
    if (rc < 0) return -1;
    if (mode == F_OK) return 0;

    uid_t uid = (flags & AT_EACCESS) ? geteuid() : getuid();
    gid_t gid = (flags & AT_EACCESS) ? getegid() : getgid();
    if (uid == 0) {
        // Root has R/W access; X_OK requires an execute bit on regular files.
        if ((mode & X_OK) && !S_ISDIR(st.st_mode) && !(st.st_mode & 0111)) {
            errno = EACCES;
            return -1;
        }
        return 0;
    }

    mode_t granted = 0;
    if (uid == st.st_uid) {
        granted = (st.st_mode >> 6) & 7U;
    } else {
        int in_group = (gid == st.st_gid);
        if (!in_group) {
            gid_t groups[16];
            int ng = getgroups(16, groups);
            for (int i = 0; i < ng; i++) {
                if (groups[i] == st.st_gid) {
                    in_group = 1;
                    break;
                }
            }
        }
        granted = in_group ? ((st.st_mode >> 3) & 7U) : (st.st_mode & 7U);
    }

    mode_t needed = 0;
    if (mode & R_OK) needed |= 4U;
    if (mode & W_OK) needed |= 2U;
    if (mode & X_OK) needed |= 1U;
    if ((granted & needed) != needed) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

int access(const char* path, int mode) {
    return faccessat(AT_FDCWD, path, mode, 0);
}

static int validate_utimens(const struct timespec times[2], int* wants_explicit) {
    *wants_explicit = 0;
    if (!times) return 0;
    for (int i = 0; i < 2; i++) {
        if (times[i].tv_nsec == UTIME_NOW || times[i].tv_nsec == UTIME_OMIT) continue;
        if (times[i].tv_nsec < 0 || times[i].tv_nsec >= 1000000000L) {
            errno = EINVAL;
            return -1;
        }
        *wants_explicit = 1;
    }
    return 0;
}

int utimensat(int directory, const char* path, const struct timespec times[2], int flags) {
    if (flags & ~AT_SYMLINK_NOFOLLOW) {
        errno = EINVAL;
        return -1;
    }
    int wants_explicit = 0;
    if (validate_utimens(times, &wants_explicit) < 0) return -1;
    struct stat st;
    if (fstatat(directory, path, &st, flags) < 0) return -1;
    if (wants_explicit) {
        errno = ENOSYS;
        return -1;
    }
    return 0;
}

int futimens(int descriptor, const struct timespec times[2]) {
    int wants_explicit = 0;
    if (validate_utimens(times, &wants_explicit) < 0) return -1;
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (wants_explicit) {
        errno = ENOSYS;
        return -1;
    }
    return 0;
}

int utimes(const char* path, const struct timeval times[2]) {
    if (!times) {
        return utimensat(AT_FDCWD, path, NULL, 0);
    }
    if (times[0].tv_usec < 0 || times[0].tv_usec >= 1000000L
        || times[1].tv_usec < 0 || times[1].tv_usec >= 1000000L) {
        errno = EINVAL;
        return -1;
    }
    struct timespec ts[2] = {
        { .tv_sec = times[0].tv_sec, .tv_nsec = times[0].tv_usec * 1000L },
        { .tv_sec = times[1].tv_sec, .tv_nsec = times[1].tv_usec * 1000L },
    };
    return utimensat(AT_FDCWD, path, ts, 0);
}

int fchmodat(int directory, const char* path, mode_t mode, int flags) {
    if (flags & ~AT_SYMLINK_NOFOLLOW) {
        errno = EINVAL;
        return -1;
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(directory, path, normalized) < 0) return -1;
    if (mode & (S_ISUID | S_ISGID | S_ISVTX)) {
        errno = EPERM;
        return -1;
    }
    NevaServiceResult dir_res = silt_fd_resolve_path(
        normalized, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE);
    if (dir_res.status == NEVA_STATUS_OK && dir_res.handle) {
        NevaDirectoryInfoV1 info = { 0 };
        NevaServiceResult q = sys_service_call(
            dir_res.handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
        if (q.status != NEVA_STATUS_OK) {
            (void)sys_handle_close(dir_res.handle);
            errno = silt_fd_status_errno(q.status);
            return -1;
        }
        NevaFileMetadataV1 meta = {
            .magic = NEVA_FILE_METADATA_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(meta),
            .fields = NEVA_METADATA_FIELD_MODE,
            .mode = mode & 0777U,
            .expected_change_generation = info.directory_generation,
        };
        NevaServiceResult set = sys_service_call(
            dir_res.handle, DIRECTORY_RPC_SET_METADATA,
            (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
            NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(dir_res.handle);
        if (set.status != NEVA_STATUS_OK) {
            errno = silt_fd_status_errno(set.status);
            return -1;
        }
        return 0;
    }
    if (dir_res.status == NEVA_STATUS_ACCESS_DENIED) {
        errno = EACCES;
        return -1;
    }
    NevaServiceResult file_res = silt_fd_resolve_path(
        normalized, 0, HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE);
    if (file_res.status != NEVA_STATUS_OK || !file_res.handle) {
        errno = silt_fd_status_errno(file_res.status);
        return -1;
    }
    NevaRemoteFileInfoV1 info = { 0 };
    if (silt_fd_query_file(file_res.handle, &info) < 0) {
        (void)sys_handle_close(file_res.handle);
        return -1;
    }
    NevaFileMetadataV1 meta = {
        .magic = NEVA_FILE_METADATA_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(meta),
        .fields = NEVA_METADATA_FIELD_MODE,
        .mode = mode & 0777U,
        .expected_change_generation = info.change_generation,
    };
    NevaServiceResult set = sys_service_call(
        file_res.handle, REMOTE_FILE_RPC_SET_METADATA,
        (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(file_res.handle);
    if (set.status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(set.status);
        return -1;
    }
    return 0;
}

int chmod(const char* path, mode_t mode) {
    return fchmodat(AT_FDCWD, path, mode, 0);
}

int fchmod(int descriptor, mode_t mode) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (description->kind != SILT_DESCRIPTION_FILE
        && description->kind != SILT_DESCRIPTION_DIRECTORY) {
        errno = EINVAL;
        return -1;
    }
    if (mode & (S_ISUID | S_ISGID | S_ISVTX)) {
        errno = EPERM;
        return -1;
    }
    // Attempt direct handle-based metadata update first to avoid path TOCTOU.
    if (description->handle) {
        if (description->kind == SILT_DESCRIPTION_DIRECTORY) {
            NevaDirectoryInfoV1 info = { 0 };
            NevaServiceResult q = sys_service_call(
                description->handle, DIRECTORY_RPC_QUERY,
                (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
                NEVA_DEADLINE_INFINITE);
            if (q.status == NEVA_STATUS_OK) {
                NevaFileMetadataV1 meta = {
                    .magic = NEVA_FILE_METADATA_MAGIC,
                    .version = NEVA_FILESYSTEM_ABI_VERSION,
                    .size = sizeof(meta),
                    .fields = NEVA_METADATA_FIELD_MODE,
                    .mode = mode & 0777U,
                    .expected_change_generation = info.directory_generation,
                };
                NevaServiceResult set = sys_service_call(
                    description->handle, DIRECTORY_RPC_SET_METADATA,
                    (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                    NEVA_DEADLINE_INFINITE);
                if (set.status == NEVA_STATUS_OK) return 0;
                if (set.status != NEVA_STATUS_ACCESS_DENIED) {
                    errno = silt_fd_status_errno(set.status);
                    return -1;
                }
            }
        } else {
            NevaRemoteFileInfoV1 info = { 0 };
            if (silt_fd_query_file(description->handle, &info) == 0) {
                NevaFileMetadataV1 meta = {
                    .magic = NEVA_FILE_METADATA_MAGIC,
                    .version = NEVA_FILESYSTEM_ABI_VERSION,
                    .size = sizeof(meta),
                    .fields = NEVA_METADATA_FIELD_MODE,
                    .mode = mode & 0777U,
                    .expected_change_generation = info.change_generation,
                };
                NevaServiceResult set = sys_service_call(
                    description->handle, REMOTE_FILE_RPC_SET_METADATA,
                    (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                    NEVA_DEADLINE_INFINITE);
                if (set.status == NEVA_STATUS_OK) return 0;
                if (set.status != NEVA_STATUS_ACCESS_DENIED) {
                    errno = silt_fd_status_errno(set.status);
                    return -1;
                }
            }
        }
    }
    if (description->path[0] == '\0') {
        errno = EACCES;
        return -1;
    }
    return fchmodat(AT_FDCWD, description->path, mode, 0);
}

int statvfs(const char* path, struct statvfs* buf) {
    (void)path; (void)buf;
    errno = ENOSYS;
    return -1;
}

int fstatvfs(int fd, struct statvfs* buf) {
    (void)fd; (void)buf;
    errno = ENOSYS;
    return -1;
}

int fchownat(int directory, const char* path, uid_t owner, gid_t group, int flags) {
    (void)directory; (void)path; (void)owner; (void)group; (void)flags;
    errno = ENOSYS;
    return -1;
}

int chown(const char* path, uid_t owner, gid_t group) {
    return fchownat(AT_FDCWD, path, owner, group, 0);
}

int lchown(const char* path, uid_t owner, gid_t group) {
    return fchownat(AT_FDCWD, path, owner, group, AT_SYMLINK_NOFOLLOW);
}

int fchown(int descriptor, uid_t owner, gid_t group) {
    (void)owner; (void)group;
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    errno = ENOSYS;
    return -1;
}

int flock(int fd, int operation) {
    SiltOpenDescription* desc = silt_fd_get(fd);
    if (!desc) return -1;
    int op = operation & ~LOCK_NB;
    if (op != LOCK_SH && op != LOCK_EX && op != LOCK_UN) {
        errno = EINVAL;
        return -1;
    }
    if (op == LOCK_UN) {
        desc->flock_mode = 0;
        return 0;
    }
    // Enforce advisory mutual exclusion across open descriptions in this
    // process matching the same (dev, ino) or path.
    struct stat target_st;
    int have_st = (fstat(fd, &target_st) == 0 && target_st.st_ino != 0);
    for (int i = 0; i < SILT_DESCRIPTION_MAX; i++) {
        SiltOpenDescription* other = &g_silt_descriptions[i];
        if (other == desc || other->kind == SILT_DESCRIPTION_FREE
            || other->flock_mode == 0) {
            continue;
        }
        int same = 0;
        if (desc->path[0] && other->path[0]
            && strcmp(desc->path, other->path) == 0) {
            same = 1;
        } else if (have_st && other->kind == desc->kind
                   && other->handle == desc->handle) {
            same = 1;
        }
        if (!same) continue;
        if (op == LOCK_EX || other->flock_mode == LOCK_EX) {
            errno = EWOULDBLOCK;
            return -1;
        }
    }
    desc->flock_mode = (uint8_t)op;
    return 0;
}
