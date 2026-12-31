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

static uint8_t probe_dir_writable(const char* normalized) {
    if (!normalized || !normalized[0]) return 0U;
    NevaServiceResult writable = silt_fd_resolve_path(
        normalized, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_CREATE);
    if (writable.status == NEVA_STATUS_OK && writable.handle) {
        (void)sys_handle_close(writable.handle);
        return 1U;
    }
    if (writable.handle) (void)sys_handle_close(writable.handle);
    return 0U;
}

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
        int writable = 0;
        if ((info.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE) == 0) {
            if (description->dir_writable == 2U) {
                description->dir_writable = probe_dir_writable(description->path);
            }
            writable = (int)description->dir_writable;
        }
        status->st_mode = S_IFDIR | ((info.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE)
            ? (mode_t)(info.mode & 0777U)
            : (writable ? 0755 : 0555));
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
    description->cached_size = info.byte_size;
    description->cached_change_gen = info.change_generation;
    description->meta_cached = 1;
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
    // Resolve once and dispatch on the kernel-verified remote object type
    // (LIBC-01), cutting regular-file stat() from 4 IPCs to 2.
    NevaServiceResult result = silt_fd_resolve_path(
        normalized, 0, HANDLE_RIGHT_METADATA_READ);
    if (result.status != NEVA_STATUS_OK || !result.handle) {
        if (result.handle) (void)sys_handle_close(result.handle);
        errno = silt_fd_status_errno(result.status);
        return -1;
    }
    NevaRemoteObjectInfoV2 remote = { 0 };
    if ((NevaStatus)(int64_t)sys_rpc(
            result.handle, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) == NEVA_STATUS_OK
        && remote.object_type == NEVA_OBJECT_TYPE_DIRECTORY) {
        NevaDirectoryInfoV1 info = { 0 };
        NevaServiceResult queried = sys_service_call(
            result.handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(result.handle);
        if (queried.status != NEVA_STATUS_OK || info.magic != NEVA_DIRECTORY_INFO_MAGIC
            || info.version != NEVA_FILESYSTEM_ABI_VERSION || info.size != sizeof(info)) {
            errno = queried.status != NEVA_STATUS_OK
                ? silt_fd_status_errno(queried.status) : EIO;
            return -1;
        }
        int dir_writable = (info.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE)
            ? 0 : (int)probe_dir_writable(normalized);
        memset(status, 0, sizeof(*status));
        status->st_ino = (ino_t)info.object_id;
        status->st_dev = (dev_t)info.volume_id;
        status->st_mode = S_IFDIR | ((info.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE)
            ? (mode_t)(info.mode & 0777U)
            : (dir_writable ? 0755 : 0555));
        status->st_nlink = 1;
        return 0;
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

#define SILT_LIBC_FILE_RPC_LOCK        9U
#define SILT_LIBC_FILE_LOCK_MAGIC      0x314B4C46U
#define SILT_LIBC_FILE_LOCK_SHARED     1U
#define SILT_LIBC_FILE_LOCK_EXCLUSIVE  2U
#define SILT_LIBC_FILE_LOCK_UNLOCK     3U
#define SILT_LIBC_FILE_LOCK_GETLK      4U
#define SILT_LIBC_FILE_LOCK_NONBLOCK   (1U << 0)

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
} SiltLibcFileLockReqV1;

_Static_assert(sizeof(SiltLibcFileLockReqV1) == 40,
               "SiltLibcFileLockReqV1 layout");

int silt_fd_remote_lock(uint32_t handle, uint32_t op, uint32_t flags,
                        uint64_t start, uint64_t length, uint32_t want_op,
                        uint32_t* holder_pid_out, uint32_t* holder_op_out) {
    if (!handle) return (int)NEVA_STATUS_NOT_SUPPORTED;
    SiltLibcFileLockReqV1 req = {
        .magic = SILT_LIBC_FILE_LOCK_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = (uint16_t)sizeof(req),
        .op = op,
        .flags = flags,
        .start = start,
        .length = length,
        .holder_pid = 0,
        .holder_op = want_op,
    };
    NevaServiceResult res = sys_service_call(
        handle, SILT_LIBC_FILE_RPC_LOCK, (uint64_t)(uintptr_t)&req,
        0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
    if (holder_pid_out) *holder_pid_out = req.holder_pid;
    if (holder_op_out) *holder_op_out = req.holder_op;
    return (int)res.status;
}

static int silt_fd_other_local_lock_exists(const SiltOpenDescription* desc) {
    for (int i = 0; i < SILT_DESCRIPTION_MAX; i++) {
        const SiltOpenDescription* other = &g_silt_descriptions[i];
        if (other == desc || other->kind == SILT_DESCRIPTION_FREE
            || other->flock_mode == 0) {
            continue;
        }
        if (desc->path[0] && other->path[0]
            && strcmp(desc->path, other->path) == 0) {
            return 1;
        }
        if (other->kind == desc->kind && other->handle == desc->handle) {
            return 1;
        }
    }
    return 0;
}

void silt_fd_release_file_lock(SiltOpenDescription* desc) {
    if (!desc || desc->flock_mode == 0) return;
    desc->flock_mode = 0;
    if (desc->kind == SILT_DESCRIPTION_FILE && desc->handle
        && !silt_fd_other_local_lock_exists(desc)) {
        (void)silt_fd_remote_lock(
            desc->handle, SILT_LIBC_FILE_LOCK_UNLOCK, 0,
            0, 0, 0, NULL, NULL);
    }
}

int silt_fd_fcntl_lock(int descriptor, SiltOpenDescription* desc,
                       int command, void* flock_ptr) {
    (void)descriptor;
    struct flock* fl = (struct flock*)flock_ptr;
    if (!fl) {
        errno = EFAULT;
        return -1;
    }
    if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK
        && fl->l_type != F_UNLCK) {
        errno = EINVAL;
        return -1;
    }
    int64_t base = 0;
    if (fl->l_whence == SEEK_SET) {
        base = 0;
    } else if (fl->l_whence == SEEK_CUR) {
        base = (int64_t)desc->offset;
    } else if (fl->l_whence == SEEK_END) {
        if (desc->kind == SILT_DESCRIPTION_FILE && desc->handle) {
            NevaRemoteFileInfoV1 info = { 0 };
            if (silt_fd_query_file(desc->handle, &info) < 0) return -1;
            base = (int64_t)info.byte_size;
        }
    } else {
        errno = EINVAL;
        return -1;
    }
    int64_t raw_start = base + (int64_t)fl->l_start;
    uint64_t start = 0;
    uint64_t length = 0;
    if (fl->l_len == 0) {
        if (raw_start < 0) { errno = EINVAL; return -1; }
        start = (uint64_t)raw_start;
        length = 0;
    } else if (fl->l_len > 0) {
        if (raw_start < 0) { errno = EINVAL; return -1; }
        start = (uint64_t)raw_start;
        length = (uint64_t)fl->l_len;
    } else {
        int64_t adj = raw_start + (int64_t)fl->l_len;
        if (adj < 0 || raw_start <= 0) { errno = EINVAL; return -1; }
        start = (uint64_t)adj;
        length = (uint64_t)(-fl->l_len);
    }

    if (command == F_GETLK) {
        if (fl->l_type == F_UNLCK) { errno = EINVAL; return -1; }
        if (desc->kind == SILT_DESCRIPTION_FILE && desc->handle) {
            uint32_t holder_pid = 0, holder_op = 0;
            uint32_t want = (fl->l_type == F_WRLCK)
                ? SILT_LIBC_FILE_LOCK_EXCLUSIVE : SILT_LIBC_FILE_LOCK_SHARED;
            int st = silt_fd_remote_lock(
                desc->handle, SILT_LIBC_FILE_LOCK_GETLK, 0,
                start, length, want, &holder_pid, &holder_op);
            if (st == NEVA_STATUS_OK && holder_pid != 0
                && (holder_op == SILT_LIBC_FILE_LOCK_SHARED
                    || holder_op == SILT_LIBC_FILE_LOCK_EXCLUSIVE)) {
                fl->l_type = (holder_op == SILT_LIBC_FILE_LOCK_EXCLUSIVE)
                    ? F_WRLCK : F_RDLCK;
                fl->l_whence = SEEK_SET;
                fl->l_start = (off_t)start;
                fl->l_len = (off_t)length;
                fl->l_pid = (pid_t)holder_pid;
                return 0;
            }
        }
        fl->l_type = F_UNLCK;
        return 0;
    }

    int acc = desc->status_flags & O_ACCMODE;
    if (fl->l_type == F_RDLCK && acc == O_WRONLY) { errno = EBADF; return -1; }
    if (fl->l_type == F_WRLCK && acc == O_RDONLY) { errno = EBADF; return -1; }
    int blocking = (command == F_SETLKW);
    if (fl->l_type == F_UNLCK) {
        desc->flock_mode = 0;
        if (desc->kind == SILT_DESCRIPTION_FILE && desc->handle) {
            (void)silt_fd_remote_lock(
                desc->handle, SILT_LIBC_FILE_LOCK_UNLOCK, 0,
                start, length, 0, NULL, NULL);
        }
        return 0;
    }

    uint32_t rop = (fl->l_type == F_WRLCK)
        ? SILT_LIBC_FILE_LOCK_EXCLUSIVE : SILT_LIBC_FILE_LOCK_SHARED;
    uint32_t rflags = blocking ? 0U : SILT_LIBC_FILE_LOCK_NONBLOCK;
    if (desc->kind == SILT_DESCRIPTION_FILE && desc->handle) {
        uint64_t epoch = sys_signal_epoch();
        for (;;) {
            int st = silt_fd_remote_lock(
                desc->handle, rop, rflags, start, length, 0, NULL, NULL);
            if (st == NEVA_STATUS_OK || st == NEVA_STATUS_NOT_SUPPORTED
                || st == NEVA_STATUS_ACCESS_DENIED) {
                break;
            }
            if (st == NEVA_STATUS_WOULD_BLOCK || st == NEVA_STATUS_BUSY) {
                if (!blocking) { errno = EAGAIN; return -1; }
                if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
                sys_sleep(5);
                if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
                continue;
            }
            errno = (st == NEVA_STATUS_LIMIT_REACHED)
                ? ENOLCK : silt_fd_status_errno((NevaStatus)st);
            return -1;
        }
    }
    desc->flock_mode = (fl->l_type == F_WRLCK) ? LOCK_EX : LOCK_SH;
    return 0;
}

int flock(int fd, int operation) {
    SiltOpenDescription* desc = silt_fd_get(fd);
    if (!desc) return -1;
    int nonblock = (operation & LOCK_NB) != 0;
    int op = operation & ~LOCK_NB;
    if (op != LOCK_SH && op != LOCK_EX && op != LOCK_UN) {
        errno = EINVAL;
        return -1;
    }
    if (op == LOCK_UN) {
        silt_fd_release_file_lock(desc);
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
    // Enforce cross-process advisory lock via fsd/vfsd FILE_RPC_LOCK.
    if (desc->kind == SILT_DESCRIPTION_FILE && desc->handle) {
        uint32_t rop = (op == LOCK_EX)
            ? SILT_LIBC_FILE_LOCK_EXCLUSIVE : SILT_LIBC_FILE_LOCK_SHARED;
        uint32_t rflags = nonblock ? SILT_LIBC_FILE_LOCK_NONBLOCK : 0U;
        uint64_t epoch = sys_signal_epoch();
        for (;;) {
            int st = silt_fd_remote_lock(
                desc->handle, rop, rflags, 0, 0, 0, NULL, NULL);
            if (st == NEVA_STATUS_OK || st == NEVA_STATUS_NOT_SUPPORTED
                || st == NEVA_STATUS_ACCESS_DENIED) {
                break;
            }
            if (st == NEVA_STATUS_WOULD_BLOCK || st == NEVA_STATUS_BUSY) {
                if (nonblock) { errno = EWOULDBLOCK; return -1; }
                if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
                sys_sleep(5);
                if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
                continue;
            }
            errno = (st == NEVA_STATUS_LIMIT_REACHED)
                ? ENOLCK : silt_fd_status_errno((NevaStatus)st);
            return -1;
        }
    }
    desc->flock_mode = (uint8_t)op;
    return 0;
}
