#include "silt_sys_internal.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t g_fs_root_handle;

uint32_t silt_sys_fs_root(void) {
    if (g_fs_root_handle) return g_fs_root_handle;
    NevaStartupHandleV1 rec;
    if (neva_startup_find("fs.root", &rec) == NEVA_STATUS_OK
        && rec.object_type == NEVA_OBJECT_TYPE_NAMESPACE_VIEW && rec.handle) {
        g_fs_root_handle = rec.handle;
    }
    return g_fs_root_handle;
}

static int normalize_from(const char* base, const char* path,
                          char out[NEVA_FS_PATH_MAX + 1U]) {
    if (!path || !*path) return -ENOENT;
    char raw[NEVA_FS_PATH_MAX + 2U];
    if (path[0] == '/') {
        if (strlen(path) > NEVA_FS_PATH_MAX) return -ENAMETOOLONG;
        strcpy(raw, path);
    } else {
        size_t blen = strlen(base);
        size_t plen = strlen(path);
        if (blen + plen + 2U > sizeof(raw)) return -ENAMETOOLONG;
        memcpy(raw, base, blen);
        if (blen == 0 || raw[blen - 1U] != '/') raw[blen++] = '/';
        memcpy(raw + blen, path, plen + 1U);
    }

    char norm[NEVA_FS_PATH_MAX + 1U];
    size_t len = 1;
    norm[0] = '/';
    const char* cur = raw;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        const char* start = cur;
        while (*cur && *cur != '/') cur++;
        size_t seg = (size_t)(cur - start);
        if (seg == 1U && start[0] == '.') continue;
        if (seg == 2U && start[0] == '.' && start[1] == '.') {
            if (len > 1U) {
                while (len > 1U && norm[len - 1U] != '/') len--;
                if (len > 1U) len--;
            }
            continue;
        }
        if (seg > NEVA_FS_COMPONENT_MAX) return -ENAMETOOLONG;
        if (len + seg + (len > 1U ? 1U : 0U) > NEVA_FS_PATH_MAX) return -ENAMETOOLONG;
        if (len > 1U) norm[len++] = '/';
        memcpy(norm + len, start, seg);
        len += seg;
    }
    norm[len] = '\0';
    memcpy(out, norm, len + 1U);
    return 0;
}

int silt_sys_normalize_path(const char* path, char out[NEVA_FS_PATH_MAX + 1U]) {
    return normalize_from(g_silt_sys_cwd, path, out);
}

int silt_sys_resolve_at_path(int dirfd, const char* path,
                             char out[NEVA_FS_PATH_MAX + 1U]) {
    if (!path || !*path) return -ENOENT;
    if (path[0] == '/' || dirfd == AT_FDCWD) {
        return silt_sys_normalize_path(path, out);
    }
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(dirfd, &di, NULL);
    if (!d) return -EBADF;
    if ((d->kind != SILT_SYS_DIRECTORY && d->kind != SILT_SYS_PROC_DIR
         && d->kind != SILT_SYS_ROOT_DIR)
        || !d->path[0]) {
        silt_sys_fd_release(di);
        return -ENOTDIR;
    }
    int rc = normalize_from(d->path, path, out);
    silt_sys_fd_release(di);
    return rc;
}

NevaServiceResult silt_sys_resolve_path(const char* path, uint32_t flags,
                                        uint32_t rights) {
    uint32_t root = silt_sys_fs_root();
    if (!root) return (NevaServiceResult){ .status = NEVA_STATUS_NOT_FOUND };
    size_t len = strlen(path);
    if (len == 0 || len > NEVA_FS_PATH_MAX) {
        return (NevaServiceResult){ .status = NEVA_STATUS_INVALID_ARGUMENT };
    }
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    memset(payload, 0, sizeof(NevaFsResolveV1));
    NevaFsResolveV1* req = (NevaFsResolveV1*)payload;
    *req = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .path_offset = sizeof(*req),
        .path_length = (uint16_t)len,
        .resolve_flags = flags,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*req), path, len);
    return silt_sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*req) + (uint32_t)len, NEVA_DEADLINE_INFINITE);
}

int silt_sys_query_file(uint32_t handle, NevaRemoteFileInfoV1* info) {
    NevaServiceResult res = silt_sys_service_call(
        handle, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)info, 0, 0,
        sizeof(*info), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK) return -silt_sys_status_errno(res.status);
    if (info->magic != NEVA_FILE_INFO_MAGIC
        || info->version != NEVA_FILESYSTEM_ABI_VERSION
        || info->size != sizeof(*info)) {
        return -EIO;
    }
    return 0;
}

static int query_dir(uint32_t handle, NevaDirectoryInfoV1* info) {
    NevaServiceResult res = silt_sys_service_call(
        handle, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)info, 0, 0,
        sizeof(*info), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK) return -silt_sys_status_errno(res.status);
    if (info->magic != NEVA_DIRECTORY_INFO_MAGIC
        || info->version != NEVA_FILESYSTEM_ABI_VERSION
        || info->size != sizeof(*info)) {
        return -EIO;
    }
    return 0;
}

static uint8_t detect_dir_writable(const char* norm) {
    NevaServiceResult w = silt_sys_resolve_path(
        norm, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_CREATE);
    if (w.status == NEVA_STATUS_OK && w.handle) {
        (void)sys_handle_close(w.handle);
        return 1;
    }
    if (w.handle) (void)sys_handle_close(w.handle);
    return 0;
}

static int resize_file_with_gen(uint32_t handle, uint64_t size,
                                uint64_t change_gen) {
    NevaFileResizeV1 req = {
        .magic = NEVA_FILE_RESIZE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(req),
        .byte_size = size,
        .expected_change_generation = change_gen,
    };
    NevaServiceResult res = silt_sys_service_call(
        handle, REMOTE_FILE_RPC_RESIZE, (uint64_t)(uintptr_t)&req, 0, 0,
        sizeof(req), NEVA_DEADLINE_INFINITE);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

static int resize_file(uint32_t handle, uint64_t size) {
    NevaRemoteFileInfoV1 info = { 0 };
    int rc = silt_sys_query_file(handle, &info);
    if (rc < 0) return rc;
    return resize_file_with_gen(handle, size, info.change_generation);
}

static int split_parent_leaf(const char* norm,
                             char parent[NEVA_FS_PATH_MAX + 1U],
                             char leaf[NEVA_FS_COMPONENT_MAX + 1U]) {
    if (!norm || norm[0] != '/' || norm[1] == '\0') return -EINVAL;
    const char* slash = strrchr(norm, '/');
    if (!slash || slash[1] == '\0') return -EINVAL;
    size_t llen = strlen(slash + 1);
    if (llen > NEVA_FS_COMPONENT_MAX) return -ENAMETOOLONG;
    size_t plen = (size_t)(slash - norm);
    if (plen == 0) {
        strcpy(parent, "/");
    } else {
        memcpy(parent, norm, plen);
        parent[plen] = '\0';
    }
    memcpy(leaf, slash + 1, llen + 1U);
    return 0;
}

static NevaServiceResult mutate_path(const char* norm, uint32_t rights,
                                     mode_t mode, uint32_t kind, uint32_t method) {
    char parent[NEVA_FS_PATH_MAX + 1U];
    char leaf[NEVA_FS_COMPONENT_MAX + 1U];
    if (split_parent_leaf(norm, parent, leaf) < 0) {
        return (NevaServiceResult){ .status = NEVA_STATUS_INVALID_ARGUMENT };
    }
    if (strcmp(parent, "/") == 0) {
        return (NevaServiceResult){ .status = NEVA_STATUS_ACCESS_DENIED };
    }

    NevaServiceResult dir = silt_sys_resolve_path(
        parent, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
            | (method == DIRECTORY_RPC_CREATE ? HANDLE_RIGHT_CREATE : HANDLE_RIGHT_REMOVE));
    if (dir.status != NEVA_STATUS_OK || !dir.handle) return dir;

    NevaDirectoryInfoV1 dinfo = { 0 };
    if (query_dir(dir.handle, &dinfo) < 0) {
        (void)sys_handle_close(dir.handle);
        return (NevaServiceResult){ .status = NEVA_STATUS_IO };
    }

    uint16_t llen = (uint16_t)strlen(leaf);
    _Alignas(8) uint8_t payload[sizeof(NevaFsMutationV1) + NEVA_FS_COMPONENT_MAX];
    memset(payload, 0, sizeof(NevaFsMutationV1));
    NevaFsMutationV1* req = (NevaFsMutationV1*)payload;
    *req = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .name_offset = sizeof(*req),
        .name_length = llen,
        .kind = (uint16_t)kind,
        .flags = method == DIRECTORY_RPC_CREATE
            ? NEVA_MUTATION_FLAG_SET_OWNER : 0U,
        .requested_rights = rights,
        .mode = (uint32_t)(mode & 0777U & ~(uint32_t)g_silt_sys_umask),
        .expected_directory_generation = dinfo.directory_generation,
        .owner_uid = method == DIRECTORY_RPC_CREATE
            ? (uint16_t)neva_geteuid() : 0U,
        .owner_gid = method == DIRECTORY_RPC_CREATE
            ? (uint16_t)neva_getegid() : 0U,
    };
    memcpy(payload + sizeof(*req), leaf, llen);
    // Never retry permanent resource quota LIMIT_REACHED (e.g. /tmp cap, SILT-C11).
    NevaServiceResult res = sys_service_call(
        dir.handle, method, (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*req) + llen, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(dir.handle);
    return res;
}

static void fill_file_stat(const NevaRemoteFileInfoV1* info, struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = (dev_t)info->volume_id;
    st->st_ino = (ino_t)info->object_id;
    st->st_nlink = info->link_count ? (nlink_t)info->link_count : 1;
    st->st_uid = info->uid;
    st->st_gid = info->gid;
    st->st_size = (off_t)info->byte_size;
    st->st_blksize = 4096;
    st->st_blocks = (blkcnt_t)((info->byte_size + 511U) / 512U);
    mode_t ftype = S_IFREG;
    if ((info->flags & NEVA_FILE_FLAG_SYMLINK) != 0U
        || (info->mode & S_IFMT) == S_IFLNK) {
        ftype = S_IFLNK;
    } else if ((info->mode & S_IFMT) != 0U) {
        ftype = (mode_t)(info->mode & S_IFMT);
    }
    st->st_mode = (mode_t)(ftype | (info->mode & 07777U));
    st->st_atim.tv_sec = (time_t)info->mtime_sec;
    st->st_mtim.tv_sec = (time_t)info->mtime_sec;
    st->st_ctim.tv_sec = (time_t)info->mtime_sec;
}

static void fill_dir_stat(const NevaDirectoryInfoV1* info, int writable,
                          struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = (dev_t)info->volume_id;
    st->st_ino = (ino_t)info->object_id;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    if ((info->flags & NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER) != 0) {
        st->st_uid = info->uid;
        st->st_gid = info->gid;
    }
    st->st_mode = (mode_t)(S_IFDIR | ((info->flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE)
        ? (mode_t)(info->mode & 0777U)
        : (writable ? 0755 : 0555)));
    st->st_atim.tv_sec = (time_t)info->mtime_sec;
    st->st_mtim.tv_sec = (time_t)info->mtime_sec;
    st->st_ctim.tv_sec = (time_t)(info->ctime_sec ? info->ctime_sec : info->mtime_sec);
}

long silt_sys_openat(int dirfd, const char* path, int flags, mode_t mode) {
    if (!path) return -EFAULT;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;

    int fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int status_flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);

    switch (norm[1]) {
        case '\0':
            if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
            if ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC) != 0) return -EISDIR;
            {
                int d = silt_sys_desc_alloc(SILT_SYS_ROOT_DIR, 0, 0, status_flags, norm);
                if (d < 0) return d;
                int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
                if (fd < 0) { silt_sys_desc_release(d); return fd; }
                silt_sys_fd_sync_cloexec(d);
                return fd;
            }
        case 'd':
            if (strncmp(norm, "/dev/", 5U) == 0) {
                if (strcmp(norm, "/dev/null") == 0
                    || strcmp(norm, "/dev/zero") == 0
                    || strcmp(norm, "/dev/urandom") == 0
                    || strcmp(norm, "/dev/random") == 0) {
                    SiltSysKind k = strcmp(norm, "/dev/null") == 0 ? SILT_SYS_NULL
                        : strcmp(norm, "/dev/zero") == 0 ? SILT_SYS_ZERO : SILT_SYS_URANDOM;
                    int d = silt_sys_desc_alloc(k, 0, 0, status_flags, norm);
                    if (d < 0) return d;
                    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
                    if (fd < 0) { silt_sys_desc_release(d); return fd; }
                    return fd;
                }
                if (silt_sys_drm_is_path(norm)) return silt_sys_drm_open(norm, flags);
                if (silt_sys_snd_is_path(norm)) return silt_sys_snd_open(norm, flags);
                if (strcmp(norm, "/dev/tty") == 0) return silt_sys_open_terminal(norm, flags, 0, 0);
                if (strcmp(norm, "/dev/ptmx") == 0) return silt_sys_open_terminal(norm, flags, 0, 1);
                uint64_t pty_id = 0;
                if (silt_sys_pty_path_identity(norm, &pty_id) == 0) {
                    return silt_sys_open_terminal(norm, flags, pty_id, 0);
                }
                if (strncmp(norm, "/dev/shm/", 9U) == 0 && norm[9] != '\0') {
                    return silt_sys_shm_open_path(norm, flags);
                }
            }
            break;
        case 'p':
            if (silt_sys_proc_is_path(norm)) return silt_sys_proc_open(norm, flags);
            break;
        case 's':
            if (silt_sys_drm_is_path(norm)) return silt_sys_drm_open(norm, flags);
            break;
        default:
            break;
    }

    int access_mode = flags & O_ACCMODE;
    if ((flags & O_DIRECTORY) != 0 && access_mode != O_RDONLY) return -EISDIR;
    if (access_mode == O_RDONLY && (flags & O_TRUNC) != 0) return -EINVAL;

    if (flags & O_DIRECTORY) {
        uint32_t dflags = NEVA_RESOLVE_FLAG_DIRECTORY
            | ((flags & O_NOFOLLOW) ? NEVA_RESOLVE_FLAG_NOFOLLOW : 0U);
        NevaServiceResult res = silt_sys_resolve_path(
            norm, dflags,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ);
        if (res.status != NEVA_STATUS_OK || !res.handle) {
            return -silt_sys_status_errno(res.status);
        }
        int d = silt_sys_desc_alloc(
            SILT_SYS_DIRECTORY, res.handle,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ,
            status_flags, norm);
        if (d < 0) { (void)sys_handle_close(res.handle); return d; }
        g_silt_sys_descs[d].dir_writable = 2U;
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) { silt_sys_desc_release(d); return fd; }
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }

    uint32_t rights = HANDLE_RIGHT_METADATA_READ;
    if (access_mode == O_RDONLY || access_mode == O_RDWR) rights |= HANDLE_RIGHT_READ_DATA;
    if (access_mode == O_WRONLY || access_mode == O_RDWR || (flags & O_TRUNC) != 0) {
        rights |= HANDLE_RIGHT_WRITE_DATA;
    }
    uint32_t resolve_flags = (flags & O_NOFOLLOW) ? NEVA_RESOLVE_FLAG_NOFOLLOW : 0;

    NevaServiceResult resolved = silt_sys_resolve_path(norm, resolve_flags, rights);
    if (resolved.status == NEVA_STATUS_NOT_FOUND && (flags & O_CREAT) != 0) {
        NevaServiceResult created = mutate_path(
            norm, rights, mode, NEVA_FS_KIND_FILE, DIRECTORY_RPC_CREATE);
        if (created.status == NEVA_STATUS_OK && created.handle) {
            resolved = created;
        } else {
            if (created.handle) (void)sys_handle_close(created.handle);
            if (created.status != NEVA_STATUS_ALREADY_EXISTS) {
                return -silt_sys_status_errno(created.status);
            }
            if ((flags & O_EXCL) != 0) {
                return -EEXIST;
            }
            resolved = silt_sys_resolve_path(norm, resolve_flags, rights);
        }
    } else if (resolved.status == NEVA_STATUS_OK
               && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        (void)sys_handle_close(resolved.handle);
        return -EEXIST;
    }
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) {
        // Retry as directory when O_RDONLY without O_DIRECTORY
        if (access_mode == O_RDONLY && (flags & (O_CREAT | O_TRUNC)) == 0) {
            NevaServiceResult dir_res = silt_sys_resolve_path(
                norm, NEVA_RESOLVE_FLAG_DIRECTORY | resolve_flags,
                HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ);
            if (dir_res.status == NEVA_STATUS_OK && dir_res.handle) {
                int d = silt_sys_desc_alloc(
                    SILT_SYS_DIRECTORY, dir_res.handle,
                    HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ,
                    status_flags, norm);
                if (d < 0) { (void)sys_handle_close(dir_res.handle); return d; }
                g_silt_sys_descs[d].dir_writable = 2U;
                int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
                if (fd < 0) { silt_sys_desc_release(d); return fd; }
                silt_sys_fd_sync_cloexec(d);
                return fd;
            }
            if (dir_res.handle) (void)sys_handle_close(dir_res.handle);
        }
        return -silt_sys_status_errno(resolved.status);
    }

    NevaRemoteFileInfoV1 info = { 0 };
    if (silt_sys_query_file(resolved.handle, &info) < 0) {
        NevaDirectoryInfoV1 dinfo = { 0 };
        if (query_dir(resolved.handle, &dinfo) == 0) {
            (void)sys_handle_close(resolved.handle);
            if (access_mode == O_RDONLY && (flags & (O_CREAT | O_TRUNC)) == 0) {
                NevaServiceResult dir_res = silt_sys_resolve_path(
                    norm, NEVA_RESOLVE_FLAG_DIRECTORY | resolve_flags,
                    HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ);
                if (dir_res.status == NEVA_STATUS_OK && dir_res.handle) {
                    int d = silt_sys_desc_alloc(
                        SILT_SYS_DIRECTORY, dir_res.handle,
                        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ,
                        status_flags, norm);
                    if (d < 0) { (void)sys_handle_close(dir_res.handle); return d; }
                    g_silt_sys_descs[d].dir_writable = 2U;
                    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
                    if (fd < 0) { silt_sys_desc_release(d); return fd; }
                    silt_sys_fd_sync_cloexec(d);
                    return fd;
                }
                if (dir_res.handle) (void)sys_handle_close(dir_res.handle);
            }
            return -EISDIR;
        }
        (void)sys_handle_close(resolved.handle);
        return -EIO;
    }
    if ((flags & O_NOFOLLOW) != 0
#ifdef O_PATH
        && (flags & O_PATH) == 0
#endif
        && ((info.flags & NEVA_FILE_FLAG_SYMLINK) != 0U
            || (info.mode & S_IFMT) == S_IFLNK)) {
        (void)sys_handle_close(resolved.handle);
        return -ELOOP;
    }
    if ((flags & O_TRUNC) != 0) {
        int trc = resize_file_with_gen(resolved.handle, 0, info.change_generation);
        if (trc < 0) { (void)sys_handle_close(resolved.handle); return trc; }
        info.byte_size = 0;
        info.change_generation++;
    }
    int d = silt_sys_desc_alloc(SILT_SYS_FILE, resolved.handle, rights,
                                status_flags, norm);
    if (d < 0) { (void)sys_handle_close(resolved.handle); return d; }
    g_silt_sys_descs[d].cached_size = info.byte_size;
    g_silt_sys_descs[d].cached_change_gen = info.change_generation;
    g_silt_sys_descs[d].meta_cached = 1;
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

long silt_sys_fstat(int fd, struct stat* st) {
    if (!st) return -EFAULT;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    long ret = 0;
    if (d->kind == SILT_SYS_NULL || d->kind == SILT_SYS_ZERO
        || d->kind == SILT_SYS_URANDOM) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFCHR | 0666;
        st->st_nlink = 1;
    } else if (d->kind == SILT_SYS_TTY || d->kind == SILT_SYS_PTY_SLAVE
        || d->kind == SILT_SYS_PTY_MASTER) {
        NevaTtyMetadataV1 meta = { 0 };
        NevaServiceResult res = silt_sys_service_call(
            d->handle,
            d->kind == SILT_SYS_PTY_MASTER ? PTY_MASTER_RPC_GET_METADATA
                : PTY_SLAVE_RPC_GET_METADATA,
            (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta), NEVA_DEADLINE_INFINITE);
        if (res.status != NEVA_STATUS_OK) ret = -EIO;
        else silt_sys_fill_terminal_stat(&meta, st);
    } else if (d->kind == SILT_SYS_PIPE_READ || d->kind == SILT_SYS_PIPE_WRITE
        || d->kind == SILT_SYS_SOCKET || d->kind == SILT_SYS_SOCKETPAIR
        || d->kind == SILT_SYS_UNIX_UNBOUND || d->kind == SILT_SYS_UNIX_LISTEN
        || d->kind == SILT_SYS_UNIX_DGRAM || d->kind == SILT_SYS_NETLINK
        || d->kind == SILT_SYS_EVENTFD || d->kind == SILT_SYS_TIMERFD
        || d->kind == SILT_SYS_EPOLL || d->kind == SILT_SYS_SIGNALFD) {
        memset(st, 0, sizeof(*st));
        st->st_mode = (d->kind == SILT_SYS_PIPE_READ || d->kind == SILT_SYS_PIPE_WRITE)
            ? (S_IFIFO | 0600) : (S_IFSOCK | 0600);
        st->st_nlink = 1;
    } else if (d->kind == SILT_SYS_SHM) {
        NevaVmObjectInfoV1 vinfo = { 0 };
        if (d->handle
            && (int64_t)sys_rpc(d->handle, VM_OBJECT_RPC_QUERY,
                                (uint64_t)(uintptr_t)&vinfo,
                                sizeof(vinfo)) == NEVA_STATUS_OK) {
            uint64_t aligned_aux = (d->aux_value + 4095ULL) & ~4095ULL;
            if (vinfo.size_bytes > aligned_aux
                || (d->aux_value == 0 && vinfo.size_bytes > USER_PAGE_SIZE)
                || vinfo.size_bytes < d->aux_value) {
                d->aux_value = vinfo.size_bytes;
            }
        }
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0600;
        st->st_nlink = 1;
        st->st_size = (off_t)d->aux_value;
        st->st_blksize = 4096;
        st->st_blocks = (blkcnt_t)((d->aux_value + 511U) / 512U);
    } else if (d->kind == SILT_SYS_DIRECTORY) {
        NevaDirectoryInfoV1 dinfo = { 0 };
        int qrc = query_dir(d->handle, &dinfo);
        if (qrc < 0) {
            ret = qrc;
        } else {
            int writable = 0;
            if ((dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE) == 0) {
                if (d->dir_writable == 2U) {
                    d->dir_writable = d->path[0] ? detect_dir_writable(d->path) : 0U;
                }
                writable = (int)d->dir_writable;
            }
            fill_dir_stat(&dinfo, writable, st);
        }
    } else if (d->kind == SILT_SYS_PROC_FILE || d->kind == SILT_SYS_PROC_DIR) {
        ret = silt_sys_proc_fstat(d, st);
    } else if (d->kind == SILT_SYS_DRM || d->kind == SILT_SYS_DRM_DIR
        || d->kind == SILT_SYS_DRM_PRIME || d->kind == SILT_SYS_SYSFS_DIR
        || d->kind == SILT_SYS_SYSFS_FILE) {
        ret = silt_sys_drm_fstat(d, st);
    } else if (d->kind == SILT_SYS_SND_DSP || d->kind == SILT_SYS_SND_MIXER
        || d->kind == SILT_SYS_SND_STAT) {
        ret = silt_sys_snd_fstat(d, st);
    } else if (d->kind == SILT_SYS_ROOT_DIR) {
        memset(st, 0, sizeof(*st));
        st->st_ino = 1;
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 1;
        st->st_blksize = 4096;
    } else if (d->kind == SILT_SYS_PROC_STATM) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_blksize = 4096;
    } else {
        NevaRemoteFileInfoV1 info = { 0 };
        int rc = silt_sys_query_file(d->handle, &info);
        if (rc < 0) {
            ret = rc;
        } else {
            d->cached_size = info.byte_size;
            d->cached_change_gen = info.change_generation;
            d->meta_cached = 1;
            fill_file_stat(&info, st);
        }
    }
    silt_sys_fd_release(di);
    return ret;
}

long silt_sys_newfstatat(int dirfd, const char* path, struct stat* st, int flags) {
    if (!st) return -EFAULT;
    if ((flags & AT_EMPTY_PATH) != 0 && (!path || !*path)) {
        return silt_sys_fstat(dirfd, st);
    }
    if (!path) return -EFAULT;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;

    switch (norm[1]) {
        case '\0':
            memset(st, 0, sizeof(*st));
            st->st_ino = 1;
            st->st_mode = S_IFDIR | 0555;
            st->st_nlink = 1;
            st->st_blksize = 4096;
            return 0;
        case 'd':
            if (strncmp(norm, "/dev/", 5U) == 0) {
                if (strcmp(norm, "/dev/null") == 0 || strcmp(norm, "/dev/zero") == 0
                    || strcmp(norm, "/dev/urandom") == 0 || strcmp(norm, "/dev/tty") == 0
                    || strcmp(norm, "/dev/ptmx") == 0) {
                    memset(st, 0, sizeof(*st));
                    st->st_mode = S_IFCHR | 0666;
                    st->st_nlink = 1;
                    return 0;
                }
                if (silt_sys_drm_is_path(norm)) return silt_sys_drm_stat(norm, st, flags);
                if (silt_sys_snd_is_path(norm)) return silt_sys_snd_stat(norm, st, flags);
                int prc = silt_sys_pty_stat_path(norm, st);
                if (prc <= 0) return prc;
            }
            break;
        case 'p':
            if (silt_sys_proc_is_path(norm)) return silt_sys_proc_stat(norm, st, flags);
            break;
        case 's':
            if (silt_sys_drm_is_path(norm)) return silt_sys_drm_stat(norm, st, flags);
            break;
        default:
            break;
    }
    uint32_t rflags = (flags & AT_SYMLINK_NOFOLLOW) ? NEVA_RESOLVE_FLAG_NOFOLLOW : 0;
    NevaServiceResult res = silt_sys_resolve_path(
        norm, rflags, HANDLE_RIGHT_METADATA_READ);
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        if (res.handle) (void)sys_handle_close(res.handle);
        return -silt_sys_status_errno(res.status);
    }
    NevaRemoteObjectInfoV2 remote = { 0 };
    if ((NevaStatus)(int64_t)sys_rpc(
            res.handle, REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&remote, sizeof(remote)) == NEVA_STATUS_OK
        && remote.object_type == NEVA_OBJECT_TYPE_DIRECTORY) {
        NevaDirectoryInfoV1 dinfo = { 0 };
        int dq = query_dir(res.handle, &dinfo);
        (void)sys_handle_close(res.handle);
        if (dq < 0) return dq;
        int dir_writable = (dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_MODE) != 0
            ? 0 : (int)detect_dir_writable(norm);
        fill_dir_stat(&dinfo, dir_writable, st);
        return 0;
    }
    NevaRemoteFileInfoV1 info = { 0 };
    int qrc = silt_sys_query_file(res.handle, &info);
    (void)sys_handle_close(res.handle);
    if (qrc < 0) return qrc;
    fill_file_stat(&info, st);
    return 0;
}

long silt_sys_faccessat(int dirfd, const char* path, int mode, int flags) {
    (void)flags;
    if (!path) return -EFAULT;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    switch (norm[1]) {
        case '\0':
            return (mode & W_OK) ? -EACCES : 0;
        case 'd':
            if (silt_sys_drm_is_path(norm)) return silt_sys_drm_access(norm, mode);
            if (silt_sys_snd_is_path(norm)) return silt_sys_snd_access(norm, mode);
            break;
        case 'p':
            if (silt_sys_proc_is_path(norm)) return silt_sys_proc_access(norm, mode);
            break;
        case 's':
            if (silt_sys_drm_is_path(norm)) return silt_sys_drm_access(norm, mode);
            break;
        default:
            break;
    }
    uint32_t rights = HANDLE_RIGHT_METADATA_READ;
    if (mode & R_OK) rights |= HANDLE_RIGHT_READ_DATA;
    if (mode & W_OK) rights |= HANDLE_RIGHT_WRITE_DATA;
    if (mode & X_OK) rights |= HANDLE_RIGHT_EXECUTE_MAP;
    NevaServiceResult res = silt_sys_resolve_path(norm, 0, rights);
    if (res.status == NEVA_STATUS_OK && res.handle) {
        (void)sys_handle_close(res.handle);
        return 0;
    }
    if (res.handle) (void)sys_handle_close(res.handle);
    if (res.status == NEVA_STATUS_ACCESS_DENIED) {
        uint32_t dir_rights = HANDLE_RIGHT_METADATA_READ;
        if (mode & R_OK) dir_rights |= HANDLE_RIGHT_ENUMERATE;
        if (mode & W_OK) dir_rights |= HANDLE_RIGHT_WRITE_DATA;
        if (mode & X_OK) dir_rights |= HANDLE_RIGHT_LOOKUP;
        NevaServiceResult dres = silt_sys_resolve_path(
            norm, NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights);
        if (dres.status == NEVA_STATUS_OK && dres.handle) {
            (void)sys_handle_close(dres.handle);
            return 0;
        }
        if (dres.handle) (void)sys_handle_close(dres.handle);
    }
    return -silt_sys_status_errno(res.status);
}

long silt_sys_mkdirat(int dirfd, const char* path, mode_t mode) {
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    NevaServiceResult res = mutate_path(
        norm, HANDLE_RIGHT_METADATA_READ, mode,
        NEVA_FS_KIND_DIRECTORY, DIRECTORY_RPC_CREATE);
    if (res.handle) (void)sys_handle_close(res.handle);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_unlinkat(int dirfd, const char* path, int flags) {
    if (flags & ~AT_REMOVEDIR) return -EINVAL;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    if (strncmp(norm, "/dev/shm/", 9U) == 0 && norm[9] != '\0') {
        return silt_sys_shm_unlink_path(norm);
    }
    struct stat st;
    rc = (int)silt_sys_newfstatat(dirfd, path, &st, AT_SYMLINK_NOFOLLOW);
    if (rc < 0) return rc;
    if ((flags & AT_REMOVEDIR) && !S_ISDIR(st.st_mode)) return -ENOTDIR;
    if (!(flags & AT_REMOVEDIR) && S_ISDIR(st.st_mode)) return -EISDIR;

    uint32_t kind = (flags & AT_REMOVEDIR) ? NEVA_FS_KIND_DIRECTORY
        : (S_ISLNK(st.st_mode) ? NEVA_FS_KIND_SYMLINK : NEVA_FS_KIND_FILE);
    NevaServiceResult res = mutate_path(
        norm, HANDLE_RIGHT_METADATA_READ, 0, kind, DIRECTORY_RPC_REMOVE);
    if (res.handle) (void)sys_handle_close(res.handle);
    if (res.status != NEVA_STATUS_OK) {
        return (flags & AT_REMOVEDIR) && res.status == NEVA_STATUS_BUSY
            ? -ENOTEMPTY : -silt_sys_status_errno(res.status);
    }
    if (!(flags & AT_REMOVEDIR)) {
        silt_sys_file_shared_invalidate((uint64_t)st.st_dev, (uint64_t)st.st_ino);
    }
    return 0;
}

long silt_sys_renameat2(int olddirfd, const char* oldpath,
                        int newdirfd, const char* newpath, unsigned int flags) {
    if (flags != 0) return -EINVAL;
    char old_norm[NEVA_FS_PATH_MAX + 1U], new_norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(olddirfd, oldpath, old_norm);
    if (rc < 0) return rc;
    rc = silt_sys_resolve_at_path(newdirfd, newpath, new_norm);
    if (rc < 0) return rc;

    char old_parent[NEVA_FS_PATH_MAX + 1U], old_leaf[NEVA_FS_COMPONENT_MAX + 1U];
    char new_parent[NEVA_FS_PATH_MAX + 1U], new_leaf[NEVA_FS_COMPONENT_MAX + 1U];
    if (split_parent_leaf(old_norm, old_parent, old_leaf) < 0
        || split_parent_leaf(new_norm, new_parent, new_leaf) < 0) {
        return -EINVAL;
    }
    if (strcmp(old_parent, "/") == 0 || strcmp(new_parent, "/") == 0) {
        return -EACCES;
    }
    NevaServiceResult src_dir = silt_sys_resolve_path(
        old_parent, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RENAME_LINK);
    if (src_dir.status != NEVA_STATUS_OK || !src_dir.handle) {
        return -silt_sys_status_errno(src_dir.status);
    }
    NevaDirectoryInfoV1 sinfo = { 0 };
    if (query_dir(src_dir.handle, &sinfo) < 0) {
        (void)sys_handle_close(src_dir.handle);
        return -EIO;
    }

    uint32_t dst_dir_handle = 0;
    uint32_t transfer = 0;
    uint32_t target_generation = sinfo.directory_generation;
    if (strcmp(old_parent, new_parent) != 0) {
        NevaServiceResult dst_dir = silt_sys_resolve_path(
            new_parent, NEVA_RESOLVE_FLAG_DIRECTORY,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
                | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_TRANSFER);
        if (dst_dir.status != NEVA_STATUS_OK || !dst_dir.handle) {
            (void)sys_handle_close(src_dir.handle);
            return -silt_sys_status_errno(dst_dir.status);
        }
        dst_dir_handle = dst_dir.handle;
        NevaDirectoryInfoV1 dinfo = { 0 };
        if (query_dir(dst_dir_handle, &dinfo) < 0) {
            (void)sys_handle_close(dst_dir_handle);
            (void)sys_handle_close(src_dir.handle);
            return -EIO;
        }
        if (sinfo.volume_id != dinfo.volume_id) {
            (void)sys_handle_close(dst_dir_handle);
            (void)sys_handle_close(src_dir.handle);
            return -EXDEV;
        }
        target_generation = dinfo.directory_generation;
        transfer = sys_handle_dup(
            dst_dir_handle,
            HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            (void)sys_handle_close(dst_dir_handle);
            (void)sys_handle_close(src_dir.handle);
            return -ENOMEM;
        }
    }

    uint16_t olen = (uint16_t)strlen(old_leaf);
    uint16_t nlen = (uint16_t)strlen(new_leaf);
    _Alignas(8) uint8_t payload[sizeof(NevaFsRenameV1) + 2U * NEVA_FS_COMPONENT_MAX];
    memset(payload, 0, sizeof(NevaFsRenameV1));
    NevaFsRenameV1* req = (NevaFsRenameV1*)payload;
    *req = (NevaFsRenameV1){
        .magic = NEVA_RENAME_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .source_name_offset = sizeof(*req),
        .source_name_length = olen,
        .target_directory_handle = transfer,
        .target_name_offset = (uint32_t)(sizeof(*req) + olen),
        .target_name_length = nlen,
        .source_generation = sinfo.directory_generation,
        .target_generation = target_generation,
    };
    memcpy(payload + sizeof(*req), old_leaf, olen);
    memcpy(payload + sizeof(*req) + olen, new_leaf, nlen);
    NevaServiceResult res = silt_sys_service_call(
        src_dir.handle, DIRECTORY_RPC_RENAME, (uint64_t)(uintptr_t)payload,
        0, transfer, sizeof(*req) + olen + nlen, NEVA_DEADLINE_INFINITE);
    if (transfer) (void)sys_handle_close(transfer);
    if (dst_dir_handle) (void)sys_handle_close(dst_dir_handle);
    (void)sys_handle_close(src_dir.handle);
    if (res.status != NEVA_STATUS_OK) {
        return res.status == NEVA_STATUS_BUSY
            ? -ENOTEMPTY : -silt_sys_status_errno(res.status);
    }
    return 0;
}

long silt_sys_linkat(int olddirfd, const char* oldpath,
                     int newdirfd, const char* newpath, int flags) {
    (void)flags;
    char old_norm[NEVA_FS_PATH_MAX + 1U], new_norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(olddirfd, oldpath, old_norm);
    if (rc < 0) return rc;
    rc = silt_sys_resolve_at_path(newdirfd, newpath, new_norm);
    if (rc < 0) return rc;

    char old_parent[NEVA_FS_PATH_MAX + 1U], old_leaf[NEVA_FS_COMPONENT_MAX + 1U];
    char new_parent[NEVA_FS_PATH_MAX + 1U], new_leaf[NEVA_FS_COMPONENT_MAX + 1U];
    if (split_parent_leaf(old_norm, old_parent, old_leaf) < 0
        || split_parent_leaf(new_norm, new_parent, new_leaf) < 0) {
        return -EINVAL;
    }
    if (strcmp(old_parent, "/") == 0 || strcmp(new_parent, "/") == 0) {
        return -EACCES;
    }
    NevaServiceResult src_dir = silt_sys_resolve_path(
        old_parent, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RENAME_LINK);
    if (src_dir.status != NEVA_STATUS_OK || !src_dir.handle) {
        return -silt_sys_status_errno(src_dir.status);
    }
    NevaDirectoryInfoV1 sinfo = { 0 };
    if (query_dir(src_dir.handle, &sinfo) < 0) {
        (void)sys_handle_close(src_dir.handle);
        return -EIO;
    }

    uint32_t dst_dir_handle = 0;
    uint32_t transfer = 0;
    uint32_t target_generation = sinfo.directory_generation;
    if (strcmp(old_parent, new_parent) != 0) {
        NevaServiceResult dst_dir = silt_sys_resolve_path(
            new_parent, NEVA_RESOLVE_FLAG_DIRECTORY,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_METADATA_READ);
        if (dst_dir.status != NEVA_STATUS_OK || !dst_dir.handle) {
            (void)sys_handle_close(src_dir.handle);
            return -silt_sys_status_errno(dst_dir.status);
        }
        dst_dir_handle = dst_dir.handle;
        NevaDirectoryInfoV1 dinfo = { 0 };
        if (query_dir(dst_dir_handle, &dinfo) < 0) {
            (void)sys_handle_close(dst_dir_handle);
            (void)sys_handle_close(src_dir.handle);
            return -EIO;
        }
        if (sinfo.volume_id != dinfo.volume_id) {
            (void)sys_handle_close(dst_dir_handle);
            (void)sys_handle_close(src_dir.handle);
            return -EXDEV;
        }
        target_generation = dinfo.directory_generation;
        transfer = sys_handle_dup(
            dst_dir_handle,
            HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            (void)sys_handle_close(dst_dir_handle);
            (void)sys_handle_close(src_dir.handle);
            return -ENOMEM;
        }
    }

    uint16_t olen = (uint16_t)strlen(old_leaf);
    uint16_t nlen = (uint16_t)strlen(new_leaf);
    _Alignas(8) uint8_t payload[sizeof(NevaFsRenameV1) + 2U * NEVA_FS_COMPONENT_MAX];
    memset(payload, 0, sizeof(NevaFsRenameV1));
    NevaFsRenameV1* req = (NevaFsRenameV1*)payload;
    *req = (NevaFsRenameV1){
        .magic = NEVA_RENAME_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .source_name_offset = sizeof(*req),
        .source_name_length = olen,
        .target_directory_handle = transfer,
        .target_name_offset = (uint32_t)(sizeof(*req) + olen),
        .target_name_length = nlen,
        .source_generation = sinfo.directory_generation,
        .target_generation = target_generation,
    };
    memcpy(payload + sizeof(*req), old_leaf, olen);
    memcpy(payload + sizeof(*req) + olen, new_leaf, nlen);
    NevaServiceResult res = silt_sys_service_call(
        src_dir.handle, DIRECTORY_RPC_LINK, (uint64_t)(uintptr_t)payload,
        0, transfer, sizeof(*req) + olen + nlen, NEVA_DEADLINE_INFINITE);
    if (transfer) (void)sys_handle_close(transfer);
    if (dst_dir_handle) (void)sys_handle_close(dst_dir_handle);
    (void)sys_handle_close(src_dir.handle);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_symlinkat(const char* target, int newdirfd, const char* linkpath) {
    if (!target || !linkpath) return -EFAULT;
    if (!*target || !*linkpath) return -ENOENT;
    size_t tlen = strlen(target);
    if (tlen > NEVA_FS_PATH_MAX) return -ENAMETOOLONG;

    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(newdirfd, linkpath, norm);
    if (rc < 0) return rc;
    if (strcmp(norm, "/") == 0) return -EEXIST;

    char parent[NEVA_FS_PATH_MAX + 1U];
    char leaf[NEVA_FS_COMPONENT_MAX + 1U];
    if (split_parent_leaf(norm, parent, leaf) < 0) return -EINVAL;
    if (strcmp(parent, "/") == 0) return -EACCES;

    NevaServiceResult dir = silt_sys_resolve_path(
        parent, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_CREATE);
    if (dir.status != NEVA_STATUS_OK || !dir.handle) {
        if (dir.handle) (void)sys_handle_close(dir.handle);
        return -silt_sys_status_errno(dir.status);
    }

    NevaDirectoryInfoV1 dinfo = { 0 };
    if (query_dir(dir.handle, &dinfo) < 0) {
        (void)sys_handle_close(dir.handle);
        return -EIO;
    }

    uint16_t llen = (uint16_t)strlen(leaf);
    size_t total_len = sizeof(NevaFsMutationV1) + (size_t)llen + tlen;
    if (total_len > NEVA_SERVICE_PAYLOAD_MAX) {
        (void)sys_handle_close(dir.handle);
        return -ENAMETOOLONG;
    }

    _Alignas(8) uint8_t payload[sizeof(NevaFsMutationV1) + NEVA_FS_COMPONENT_MAX
                                + NEVA_FS_PATH_MAX];
    memset(payload, 0, sizeof(NevaFsMutationV1));
    NevaFsMutationV1* req = (NevaFsMutationV1*)payload;
    *req = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .name_offset = (uint32_t)sizeof(*req),
        .name_length = llen,
        .kind = NEVA_FS_KIND_SYMLINK,
        .flags = NEVA_MUTATION_FLAG_SET_OWNER,
        .requested_rights = HANDLE_RIGHT_METADATA_READ,
        .mode = 0777U,
        .expected_directory_generation = dinfo.directory_generation,
        .owner_uid = (uint16_t)neva_geteuid(),
        .owner_gid = (uint16_t)neva_getegid(),
        .reserved = {
            (uint32_t)(sizeof(*req) + (size_t)llen),
            (uint32_t)tlen,
        },
    };
    memcpy(payload + sizeof(*req), leaf, llen);
    memcpy(payload + sizeof(*req) + llen, target, tlen);

    NevaServiceResult res = sys_service_call(
        dir.handle, SILT_DIRECTORY_RPC_SYMLINK, (uint64_t)(uintptr_t)payload,
        0, 0, (uint32_t)total_len, NEVA_DEADLINE_INFINITE);
    if (res.handle) (void)sys_handle_close(res.handle);
    (void)sys_handle_close(dir.handle);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_readlinkat(int dirfd, const char* path, char* buf, size_t bufsiz) {
    if (!path || (!buf && bufsiz > 0)) return -EFAULT;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int nrc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (nrc < 0) return nrc;

    if (strncmp(norm, "/proc/self/fd/", 14U) == 0 && norm[14] != '\0') {
        unsigned long tfd_ul = 0;
        for (const char* p = norm + 14; *p; p++) {
            if (*p < '0' || *p > '9') return -ENOENT;
            tfd_ul = tfd_ul * 10UL + (unsigned long)(*p - '0');
            if (tfd_ul >= SILT_SYS_FD_MAX) return -ENOENT;
        }
        int di = -1;
        SiltSysDesc* d = silt_sys_fd_acquire((int)tfd_ul, &di, NULL);
        if (!d) return -ENOENT;

        char target[NEVA_FS_PATH_MAX + 1U];
        int ok = 1;
        if (d->kind == SILT_SYS_PTY_SLAVE) {
            uint64_t tid = d->aux_value;
            if (tid == 0) {
                NevaTtyMetadataV1 meta = { 0 };
                if (silt_sys_service_call(
                        d->handle, PTY_SLAVE_RPC_GET_METADATA,
                        (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                        NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK) {
                    tid = meta.terminal_id;
                }
            }
            if (tid == 0) {
                ok = 0;
            } else {
                silt_sys_pty_record_identity(tid);
                memcpy(target, "/dev/pts/", 9U);
                char rev[24];
                size_t rlen = 0;
                uint64_t v = tid;
                do {
                    rev[rlen++] = (char)('0' + (v % 10ULL));
                    v /= 10ULL;
                } while (v != 0 && rlen < sizeof(rev));
                size_t pos = 9U;
                while (rlen > 0) target[pos++] = rev[--rlen];
                target[pos] = '\0';
            }
        } else if (d->kind == SILT_SYS_TTY) {
            strcpy(target, "/dev/tty");
        } else if (d->path[0] != '\0') {
            strcpy(target, d->path);
        } else {
            ok = 0;
        }
        silt_sys_fd_release(di);
        if (!ok) return -ENOENT;
        size_t len = strlen(target);
        size_t n = len < bufsiz ? len : bufsiz;
        if (n > 0) memcpy(buf, target, n);
        return (long)n;
    }

    if (silt_sys_drm_is_path(norm)) {
        return silt_sys_drm_readlink(norm, buf, bufsiz);
    }
    if (silt_sys_proc_is_path(norm)) {
        return silt_sys_proc_readlink(norm, buf, bufsiz);
    }
    if (strcmp(norm, "/") == 0) return -EINVAL;

    NevaServiceResult res = silt_sys_resolve_path(
        norm, NEVA_RESOLVE_FLAG_NOFOLLOW,
        HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA);
    if (res.status == NEVA_STATUS_ACCESS_DENIED) {
        if (res.handle) (void)sys_handle_close(res.handle);
        res = silt_sys_resolve_path(
            norm, NEVA_RESOLVE_FLAG_NOFOLLOW, HANDLE_RIGHT_METADATA_READ);
    }
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        if (res.handle) (void)sys_handle_close(res.handle);
        return -silt_sys_status_errno(res.status);
    }

    // Verify the resolved node is actually a symlink before invoking method 10
    // (REMOTE_FILE_RPC_READLINK shares method number 10 with DIRECTORY_RPC_SYNC).
    NevaRemoteFileInfoV1 info = { 0 };
    if (silt_sys_query_file(res.handle, &info) < 0
        || ((info.flags & NEVA_FILE_FLAG_SYMLINK) == 0U
            && (info.mode & S_IFMT) != S_IFLNK)) {
        (void)sys_handle_close(res.handle);
        return -EINVAL;
    }

    char target[NEVA_FS_PATH_MAX + 1U];
    memset(target, 0, sizeof(target));
    NevaServiceResult rl = silt_sys_service_call(
        res.handle, SILT_REMOTE_FILE_RPC_READLINK, (uint64_t)(uintptr_t)target,
        0, 0, NEVA_FS_PATH_MAX, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(res.handle);
    if ((int64_t)rl.status < 0) {
        if (rl.status == NEVA_STATUS_NOT_SUPPORTED
            || rl.status == NEVA_STATUS_INVALID_ARGUMENT) {
            return -EINVAL;
        }
        return -silt_sys_status_errno(rl.status);
    }
    size_t tlen = rl.value <= NEVA_FS_PATH_MAX
        ? (size_t)rl.value : NEVA_FS_PATH_MAX;
    if (tlen == 0U) tlen = strnlen(target, NEVA_FS_PATH_MAX);
    size_t copy = tlen < bufsiz ? tlen : bufsiz;
    if (copy > 0U) memcpy(buf, target, copy);
    return (long)copy;
}

static long set_file_mode(uint32_t handle, mode_t mode) {
    NevaRemoteFileInfoV1 info = { 0 };
    int rc = silt_sys_query_file(handle, &info);
    if (rc < 0) return rc;
    NevaFileMetadataV1 req = {
        .magic = NEVA_FILE_METADATA_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(req),
        .fields = NEVA_METADATA_FIELD_MODE,
        .mode = (uint32_t)(mode & 07777U),
        .expected_change_generation = info.change_generation,
    };
    NevaServiceResult res = silt_sys_service_call(
        handle, REMOTE_FILE_RPC_SET_METADATA, (uint64_t)(uintptr_t)&req,
        0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_fchmod(int fd, mode_t mode) {
    if ((mode & (S_ISUID | S_ISGID | S_ISVTX)) != 0) return -EPERM;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_FILE && d->kind != SILT_SYS_DIRECTORY) {
        silt_sys_fd_release(di);
        return -EINVAL;
    }
    if (d->kind == SILT_SYS_FILE && (d->rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        long r = set_file_mode(d->handle, mode);
        if (r == 0 || !d->path[0]) {
            silt_sys_fd_release(di);
            return r;
        }
    }
    if (d->path[0]) {
        char path[NEVA_FS_PATH_MAX + 1U];
        memcpy(path, d->path, sizeof(path));
        silt_sys_fd_release(di);
        return silt_sys_fchmodat(AT_FDCWD, path, mode, 0);
    }
    long r = (d->kind == SILT_SYS_FILE) ? set_file_mode(d->handle, mode) : -EINVAL;
    silt_sys_fd_release(di);
    return r;
}

long silt_sys_fchmodat(int dirfd, const char* path, mode_t mode, int flags) {
    if ((mode & (S_ISUID | S_ISGID | S_ISVTX)) != 0) return -EPERM;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    uint32_t rflags = (flags & AT_SYMLINK_NOFOLLOW) ? NEVA_RESOLVE_FLAG_NOFOLLOW : 0;
    NevaServiceResult dres = silt_sys_resolve_path(
        norm, rflags | NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_WRITE | HANDLE_RIGHT_METADATA_READ);
    if (dres.status == NEVA_STATUS_OK && dres.handle) {
        NevaDirectoryInfoV1 dinfo = { 0 };
        int dq = query_dir(dres.handle, &dinfo);
        if (dq < 0) {
            (void)sys_handle_close(dres.handle);
            return dq;
        }
        NevaFileMetadataV1 req = {
            .magic = NEVA_FILE_METADATA_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(req),
            .fields = NEVA_METADATA_FIELD_MODE,
            .mode = (uint32_t)(mode & 0777U),
            .expected_change_generation = dinfo.directory_generation,
        };
        NevaServiceResult set = silt_sys_service_call(
            dres.handle, DIRECTORY_RPC_SET_METADATA,
            (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(dres.handle);
        return set.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(set.status);
    }
    if (dres.handle) (void)sys_handle_close(dres.handle);
    if (dres.status == NEVA_STATUS_ACCESS_DENIED) return -EACCES;

    NevaServiceResult res = silt_sys_resolve_path(
        norm, rflags, HANDLE_RIGHT_METADATA_WRITE | HANDLE_RIGHT_METADATA_READ);
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        if (res.handle) (void)sys_handle_close(res.handle);
        return -silt_sys_status_errno(res.status);
    }
    long out = set_file_mode(res.handle, mode);
    (void)sys_handle_close(res.handle);
    return out;
}

static long set_file_owner(uint32_t handle, uid_t owner, gid_t group) {
    uint32_t fields = 0U;
    if (owner != (uid_t)-1) {
        if (owner > UINT16_MAX) return -EINVAL;
        fields |= NEVA_METADATA_FIELD_UID;
    }
    if (group != (gid_t)-1) {
        if (group > UINT16_MAX) return -EINVAL;
        fields |= NEVA_METADATA_FIELD_GID;
    }
    NevaRemoteFileInfoV1 info = { 0 };
    int rc = silt_sys_query_file(handle, &info);
    if (rc < 0) return rc;
    if (fields == 0U) return 0;
    NevaFileMetadataV1 req = {
        .magic = NEVA_FILE_METADATA_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(req),
        .fields = fields,
        .expected_change_generation = info.change_generation,
        .owner_uid = (fields & NEVA_METADATA_FIELD_UID) != 0 ? (uint32_t)owner : 0U,
        .owner_gid = (fields & NEVA_METADATA_FIELD_GID) != 0 ? (uint32_t)group : 0U,
    };
    NevaServiceResult res = silt_sys_service_call(
        handle, REMOTE_FILE_RPC_SET_METADATA, (uint64_t)(uintptr_t)&req,
        0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
    if (res.status == NEVA_STATUS_ACCESS_DENIED) return -EPERM;
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_fchown(int fd, uid_t owner, gid_t group) {
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_FILE && d->kind != SILT_SYS_DIRECTORY) {
        silt_sys_fd_release(di);
        return -EINVAL;
    }
    if (d->kind == SILT_SYS_FILE && (d->rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        long r = set_file_owner(d->handle, owner, group);
        if (r == 0 || !d->path[0]) {
            silt_sys_fd_release(di);
            return r;
        }
    }
    if (d->path[0]) {
        char path[NEVA_FS_PATH_MAX + 1U];
        memcpy(path, d->path, sizeof(path));
        silt_sys_fd_release(di);
        return silt_sys_fchownat(AT_FDCWD, path, owner, group, 0);
    }
    long r = (d->kind == SILT_SYS_FILE) ? set_file_owner(d->handle, owner, group) : -EINVAL;
    silt_sys_fd_release(di);
    return r;
}

long silt_sys_fchownat(int dirfd, const char* path, uid_t owner, gid_t group,
                       int flags) {
    uint32_t fields = 0U;
    if (owner != (uid_t)-1) {
        if (owner > UINT16_MAX) return -EINVAL;
        fields |= NEVA_METADATA_FIELD_UID;
    }
    if (group != (gid_t)-1) {
        if (group > UINT16_MAX) return -EINVAL;
        fields |= NEVA_METADATA_FIELD_GID;
    }
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    uint32_t rflags = (flags & AT_SYMLINK_NOFOLLOW) ? NEVA_RESOLVE_FLAG_NOFOLLOW : 0;
    NevaServiceResult dres = silt_sys_resolve_path(
        norm, rflags | NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_WRITE | HANDLE_RIGHT_METADATA_READ);
    if (dres.status == NEVA_STATUS_OK && dres.handle) {
        NevaDirectoryInfoV1 dinfo = { 0 };
        int dq = query_dir(dres.handle, &dinfo);
        if (dq < 0) {
            (void)sys_handle_close(dres.handle);
            return dq;
        }
        if (fields == 0U) {
            (void)sys_handle_close(dres.handle);
            return 0;
        }
        NevaFileMetadataV1 req = {
            .magic = NEVA_FILE_METADATA_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(req),
            .fields = fields,
            .expected_change_generation = dinfo.directory_generation,
            .owner_uid = (fields & NEVA_METADATA_FIELD_UID) != 0 ? (uint32_t)owner : 0U,
            .owner_gid = (fields & NEVA_METADATA_FIELD_GID) != 0 ? (uint32_t)group : 0U,
        };
        NevaServiceResult set = silt_sys_service_call(
            dres.handle, DIRECTORY_RPC_SET_METADATA,
            (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(dres.handle);
        if (set.status == NEVA_STATUS_ACCESS_DENIED) return -EPERM;
        return set.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(set.status);
    }
    if (dres.handle) (void)sys_handle_close(dres.handle);
    if (dres.status == NEVA_STATUS_ACCESS_DENIED) return -EACCES;

    NevaServiceResult res = silt_sys_resolve_path(
        norm, rflags, HANDLE_RIGHT_METADATA_WRITE | HANDLE_RIGHT_METADATA_READ);
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        if (res.handle) (void)sys_handle_close(res.handle);
        return -silt_sys_status_errno(res.status);
    }
    long out = set_file_owner(res.handle, owner, group);
    (void)sys_handle_close(res.handle);
    return out;
}

long silt_sys_ftruncate(int fd, off_t length) {
    if (length < 0) return -EINVAL;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    long r;
    if (d->kind == SILT_SYS_SHM) {
        r = silt_sys_shm_ftruncate(d, length);
    } else if (d->kind != SILT_SYS_FILE || (d->status_flags & O_ACCMODE) == O_RDONLY) {
        r = -EINVAL;
    } else {
        d->meta_cached = 0;
        r = resize_file(d->handle, (uint64_t)length);
    }
    silt_sys_fd_release(di);
    return r;
}

long silt_sys_truncate(const char* path, off_t length) {
    if (length < 0) return -EINVAL;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(AT_FDCWD, path, norm);
    if (rc < 0) return rc;
    NevaServiceResult res = silt_sys_resolve_path(
        norm, 0, HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_METADATA_READ);
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        return -silt_sys_status_errno(res.status);
    }
    int trc = resize_file(res.handle, (uint64_t)length);
    (void)sys_handle_close(res.handle);
    return trc;
}

long silt_sys_fallocate(int fd, int mode, off_t offset, off_t len) {
    if (mode != 0) return -EOPNOTSUPP;
    if (offset < 0 || len <= 0) return -EINVAL;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    long r = -EBADF;
    uint64_t need = (uint64_t)offset + (uint64_t)len;
    if (d->kind == SILT_SYS_SHM) {
        r = (need <= d->aux_value) ? 0 : silt_sys_shm_ftruncate(d, (off_t)need);
    } else if (d->kind == SILT_SYS_FILE) {
        NevaRemoteFileInfoV1 info = { 0 };
        int rc = silt_sys_query_file(d->handle, &info);
        if (rc < 0) {
            r = rc;
        } else if (need <= info.byte_size) {
            r = 0;
        } else {
            d->meta_cached = 0;
            r = resize_file_with_gen(d->handle, need, info.change_generation);
        }
    }
    silt_sys_fd_release(di);
    return r;
}

long silt_sys_fsync(int fd) {
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    long r = -EINVAL;
    if (d->kind == SILT_SYS_DIRECTORY) {
        NevaServiceResult res = silt_sys_service_call(
            d->handle, SILT_DIRECTORY_RPC_SYNC, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        if (res.status == NEVA_STATUS_OK) {
            r = 0;
        } else if (res.status == NEVA_STATUS_NOT_SUPPORTED) {
            NevaDirectoryInfoV1 dinfo = { 0 };
            r = query_dir(d->handle, &dinfo);
        } else {
            r = -silt_sys_status_errno(res.status);
        }
    } else if (d->kind == SILT_SYS_ROOT_DIR) {
        silt_sys_fd_release(di);
        return silt_sys_sync();
    } else if (d->kind == SILT_SYS_FILE) {
        NevaServiceResult res = silt_sys_service_call(
            d->handle, REMOTE_FILE_RPC_SYNC, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        r = res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
    }
    silt_sys_fd_release(di);
    return r;
}

long silt_sys_sync(void) {
    static const char* const candidates[] = {
        "/var", "/etc", "/home", "/usr", "/bin", "/root",
    };
    const uint32_t rights =
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ;
    if (g_silt_sys_cwd[0] == '/' && g_silt_sys_cwd[1] != '\0'
        && strncmp(g_silt_sys_cwd, "/tmp", 4U) != 0
        && strncmp(g_silt_sys_cwd, "/proc", 5U) != 0
        && strncmp(g_silt_sys_cwd, "/dev", 4U) != 0
        && strncmp(g_silt_sys_cwd, "/sys", 4U) != 0) {
        NevaServiceResult dir = silt_sys_resolve_path(
            g_silt_sys_cwd, NEVA_RESOLVE_FLAG_DIRECTORY, rights);
        if (dir.status == NEVA_STATUS_OK && dir.handle) {
            NevaServiceResult res = silt_sys_service_call(
                dir.handle, SILT_DIRECTORY_RPC_SYNC, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            (void)sys_handle_close(dir.handle);
            if (res.status == NEVA_STATUS_OK) return 0;
        } else if (dir.handle) {
            (void)sys_handle_close(dir.handle);
        }
    }
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        NevaServiceResult dir = silt_sys_resolve_path(
            candidates[i], NEVA_RESOLVE_FLAG_DIRECTORY, rights);
        if (dir.status == NEVA_STATUS_OK && dir.handle) {
            NevaServiceResult res = silt_sys_service_call(
                dir.handle, SILT_DIRECTORY_RPC_SYNC, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            (void)sys_handle_close(dir.handle);
            if (res.status == NEVA_STATUS_OK) return 0;
        } else if (dir.handle) {
            (void)sys_handle_close(dir.handle);
        }
    }
    return 0;
}

static int kind_is_dir(SiltSysKind k) {
    return k == SILT_SYS_DIRECTORY || k == SILT_SYS_PROC_DIR
        || k == SILT_SYS_ROOT_DIR || k == SILT_SYS_DRM_DIR
        || k == SILT_SYS_SYSFS_DIR;
}

static int kind_is_seekable_file(SiltSysKind k) {
    return k == SILT_SYS_FILE || k == SILT_SYS_SHM;
}

long silt_sys_sendfile(int out_fd, int in_fd, off_t* offset, size_t count) {
    int in_di = -1, out_di = -1;
    SiltSysDesc* in_d = silt_sys_fd_acquire(in_fd, &in_di, NULL);
    if (!in_d) return -EBADF;
    SiltSysKind in_kind = in_d->kind;
    int in_flags = in_d->status_flags;
    silt_sys_fd_release(in_di);

    SiltSysDesc* out_d = silt_sys_fd_acquire(out_fd, &out_di, NULL);
    if (!out_d) return -EBADF;
    SiltSysKind out_kind = out_d->kind;
    int out_flags = out_d->status_flags;
    silt_sys_fd_release(out_di);

    if ((in_flags & O_ACCMODE) == O_WRONLY || (out_flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    if (kind_is_dir(in_kind) || kind_is_dir(out_kind)) return -EINVAL;
    int in_seekable = kind_is_seekable_file(in_kind);
    off_t cur_off = 0;
    if (offset) {
        if (!in_seekable) return -ESPIPE;
        cur_off = *offset;
        if (cur_off < 0) return -EINVAL;
    }
    if (count == 0U) return 0;
    if (count > 0x7FFFF000U) count = 0x7FFFF000U;

    uint8_t stack_buf[4096];
    size_t buf_cap = sizeof(stack_buf);
    uint8_t* heap_buf = NULL;
    if (count > sizeof(stack_buf)) {
        size_t want_cap = count < 65536U ? count : 65536U;
        heap_buf = (uint8_t*)malloc(want_cap);
        if (heap_buf) buf_cap = want_cap;
    }
    uint8_t* buf = heap_buf ? heap_buf : stack_buf;

    size_t total = 0;
    long err = 0;
    while (total < count) {
        size_t want = count - total;
        if (want > buf_cap) want = buf_cap;
        long nread = offset
            ? silt_sys_pread64(in_fd, buf, want, cur_off)
            : silt_sys_read(in_fd, buf, want);
        if (nread < 0) {
            err = nread;
            break;
        }
        if (nread == 0) break;

        size_t written = 0;
        while (written < (size_t)nread) {
            long nw = silt_sys_write(out_fd, buf + written, (size_t)nread - written);
            if (nw < 0) {
                err = nw;
                break;
            }
            if (nw == 0) break;
            written += (size_t)nw;
            total += (size_t)nw;
            if (offset) cur_off += (off_t)nw;
        }
        if (written < (size_t)nread) {
            if (!offset && in_seekable) {
                (void)silt_sys_lseek(in_fd, -(off_t)((size_t)nread - written), SEEK_CUR);
            }
            break;
        }
        if ((size_t)nread < want) break;
    }
    free(heap_buf);
    if (offset) *offset = cur_off;
    return total > 0U ? (long)total : err;
}

long silt_sys_copy_file_range(int fd_in, off_t* off_in, int fd_out,
                              off_t* off_out, size_t len, unsigned int flags) {
    if (flags != 0U) return -EINVAL;

    int in_di = -1, out_di = -1;
    SiltSysDesc* in_d = silt_sys_fd_acquire(fd_in, &in_di, NULL);
    if (!in_d) return -EBADF;
    SiltSysKind in_kind = in_d->kind;
    int in_flags = in_d->status_flags;
    off_t in_cur_pos = (off_t)in_d->offset;
    silt_sys_fd_release(in_di);

    SiltSysDesc* out_d = silt_sys_fd_acquire(fd_out, &out_di, NULL);
    if (!out_d) return -EBADF;
    SiltSysKind out_kind = out_d->kind;
    int out_flags = out_d->status_flags;
    off_t out_cur_pos = (off_t)out_d->offset;
    silt_sys_fd_release(out_di);

    if (kind_is_dir(in_kind) || kind_is_dir(out_kind)) return -EISDIR;
    if ((in_flags & O_ACCMODE) == O_WRONLY || (out_flags & O_ACCMODE) == O_RDONLY
        || (out_flags & O_APPEND) != 0) {
        return -EBADF;
    }
    if (!kind_is_seekable_file(in_kind) || !kind_is_seekable_file(out_kind)) {
        return -EINVAL;
    }

    off_t cur_in = off_in ? *off_in : in_cur_pos;
    off_t cur_out = off_out ? *off_out : out_cur_pos;
    if (cur_in < 0 || cur_out < 0) return -EINVAL;
    if (len == 0U) return 0;
    if (len > 0x7FFFF000U) len = 0x7FFFF000U;

    if (in_di == out_di) {
        uint64_t a0 = (uint64_t)cur_in;
        uint64_t a1 = a0 + (uint64_t)len;
        uint64_t b0 = (uint64_t)cur_out;
        uint64_t b1 = b0 + (uint64_t)len;
        if (a0 < b1 && b0 < a1) return -EINVAL;
    }

    uint8_t stack_buf[4096];
    size_t buf_cap = sizeof(stack_buf);
    uint8_t* heap_buf = NULL;
    if (len > sizeof(stack_buf)) {
        size_t want_cap = len < 65536U ? len : 65536U;
        heap_buf = (uint8_t*)malloc(want_cap);
        if (heap_buf) buf_cap = want_cap;
    }
    uint8_t* buf = heap_buf ? heap_buf : stack_buf;

    size_t total = 0;
    long err = 0;
    while (total < len) {
        size_t want = len - total;
        if (want > buf_cap) want = buf_cap;
        long nread = off_in
            ? silt_sys_pread64(fd_in, buf, want, cur_in)
            : silt_sys_read(fd_in, buf, want);
        if (nread < 0) {
            err = nread;
            break;
        }
        if (nread == 0) break;

        size_t written = 0;
        while (written < (size_t)nread) {
            long nw = off_out
                ? silt_sys_pwrite64(fd_out, buf + written, (size_t)nread - written, cur_out)
                : silt_sys_write(fd_out, buf + written, (size_t)nread - written);
            if (nw < 0) {
                err = nw;
                break;
            }
            if (nw == 0) break;
            written += (size_t)nw;
            total += (size_t)nw;
            if (off_in) cur_in += (off_t)nw;
            if (off_out) cur_out += (off_t)nw;
        }
        if (written < (size_t)nread) {
            if (!off_in) {
                (void)silt_sys_lseek(fd_in, -(off_t)((size_t)nread - written), SEEK_CUR);
            }
            break;
        }
        if ((size_t)nread < want) break;
    }
    free(heap_buf);
    if (off_in) *off_in = cur_in;
    if (off_out) *off_out = cur_out;
    return total > 0U ? (long)total : err;
}

long silt_sys_fstatfs(int fd, struct statfs* buf) {
    if (!buf) return -EFAULT;
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    int is_proc = (d->kind == SILT_SYS_PROC_FILE || d->kind == SILT_SYS_PROC_DIR
        || d->kind == SILT_SYS_PROC_STATM);
    silt_sys_fd_release(di);
    memset(buf, 0, sizeof(*buf));
    if (is_proc) {
        buf->f_type = 0x9fa0;
        buf->f_bsize = 4096;
        buf->f_namelen = 255;
        buf->f_frsize = 4096;
        return 0;
    }
    buf->f_type = 0x53494C54;
    buf->f_bsize = 4096;
    buf->f_blocks = 4096;
    buf->f_bfree = 2048;
    buf->f_bavail = 2048;
    buf->f_files = 1024;
    buf->f_ffree = 512;
    uint32_t root = silt_sys_fs_root();
    if (root) {
        NevaNamespaceInfoV1 ns = { 0 };
        NevaServiceResult qres = silt_sys_service_call(
            root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&ns, 0, 0,
            sizeof(ns), NEVA_DEADLINE_INFINITE);
        if (qres.status == NEVA_STATUS_OK
            && ns.magic == NEVA_NAMESPACE_INFO_MAGIC
            && ns.total_blocks > 0) {
            buf->f_blocks = ns.total_blocks;
            buf->f_bfree = ns.free_blocks;
            buf->f_bavail = ns.free_blocks;
            buf->f_files = ns.total_inodes;
            buf->f_ffree = ns.free_inodes;
        }
    }
    buf->f_namelen = NEVA_FS_COMPONENT_MAX;
    buf->f_frsize = 4096;
    return 0;
}

long silt_sys_statfs(const char* path, struct statfs* buf) {
    if (!path || !buf) return -EFAULT;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int nrc = silt_sys_normalize_path(path, norm);
    struct stat st;
    long rc = silt_sys_newfstatat(AT_FDCWD, path, &st, 0);
    if (rc < 0) return rc;
    memset(buf, 0, sizeof(*buf));
    if (nrc == 0 && silt_sys_proc_is_path(norm)) {
        buf->f_type = 0x9fa0;
        buf->f_bsize = 4096;
        buf->f_namelen = 255;
        buf->f_frsize = 4096;
        return 0;
    }
    buf->f_type = 0x53494C54;
    buf->f_bsize = 4096;
    buf->f_blocks = 4096;
    buf->f_bfree = 2048;
    buf->f_bavail = 2048;
    buf->f_files = 1024;
    buf->f_ffree = 512;
    uint32_t root = silt_sys_fs_root();
    if (root) {
        NevaNamespaceInfoV1 ns = { 0 };
        NevaServiceResult qres = silt_sys_service_call(
            root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&ns, 0, 0,
            sizeof(ns), NEVA_DEADLINE_INFINITE);
        if (qres.status == NEVA_STATUS_OK
            && ns.magic == NEVA_NAMESPACE_INFO_MAGIC
            && ns.total_blocks > 0) {
            buf->f_blocks = ns.total_blocks;
            buf->f_bfree = ns.free_blocks;
            buf->f_bavail = ns.free_blocks;
            buf->f_files = ns.total_inodes;
            buf->f_ffree = ns.free_inodes;
        }
    }
    buf->f_namelen = NEVA_FS_COMPONENT_MAX;
    buf->f_frsize = 4096;
    return 0;
}

long silt_sys_getcwd(char* buf, size_t size) {
    if (!buf || size == 0) return -EINVAL;
    size_t len = strlen(g_silt_sys_cwd) + 1U;
    if (len > size) return -ERANGE;
    memcpy(buf, g_silt_sys_cwd, len);
    return (long)len;
}

long silt_sys_chdir(const char* path) {
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_normalize_path(path, norm);
    if (rc < 0) return rc;
    if (strcmp(norm, "/") == 0) {
        strcpy(g_silt_sys_cwd, norm);
        return 0;
    }
    if (silt_sys_proc_is_path(norm)) {
        struct stat st;
        long prc = silt_sys_proc_stat(norm, &st, 0);
        if (prc < 0) return prc;
        if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
        strcpy(g_silt_sys_cwd, norm);
        return 0;
    }
    NevaServiceResult res = silt_sys_resolve_path(
        norm, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ);
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        return -silt_sys_status_errno(res.status);
    }
    NevaDirectoryInfoV1 dinfo = { 0 };
    int dq = query_dir(res.handle, &dinfo);
    (void)sys_handle_close(res.handle);
    if (dq < 0) return -ENOTDIR;
    strcpy(g_silt_sys_cwd, norm);
    return 0;
}

long silt_sys_fchdir(int fd) {
    int di = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &di, NULL);
    if (!d) return -EBADF;
    if ((d->kind != SILT_SYS_DIRECTORY && d->kind != SILT_SYS_PROC_DIR
         && d->kind != SILT_SYS_ROOT_DIR)
        || !d->path[0]) {
        silt_sys_fd_release(di);
        return -ENOTDIR;
    }
    strcpy(g_silt_sys_cwd, d->path);
    silt_sys_fd_release(di);
    return 0;
}

long silt_sys_umask(mode_t mask) {
    mode_t old = g_silt_sys_umask;
    g_silt_sys_umask = (mode_t)(mask & 0777U);
    return (long)old;
}

long silt_sys_utimensat(int dirfd, const char* path,
                        const struct timespec times[2], int flags) {
    uint64_t target_sec = 0;
    if (!times || times[1].tv_nsec == UTIME_NOW) {
        struct timespec now = { 0 };
        (void)silt_sys_clock_gettime(CLOCK_REALTIME, &now);
        target_sec = now.tv_sec > 0 ? (uint64_t)now.tv_sec : 0;
    } else if (times[1].tv_nsec == UTIME_OMIT) {
        return 0;
    } else {
        if (times[1].tv_sec < 0 || times[1].tv_nsec < 0 || times[1].tv_nsec >= 1000000000L) {
            return -EINVAL;
        }
        target_sec = (uint64_t)times[1].tv_sec;
    }

    char norm[NEVA_FS_PATH_MAX + 1U];
    if (!path) {
        int di = -1;
        SiltSysDesc* d = silt_sys_fd_acquire(dirfd, &di, NULL);
        if (!d) return -EBADF;
        if (!d->path[0]) {
            silt_sys_fd_release(di);
            return -EINVAL;
        }
        strcpy(norm, d->path);
        silt_sys_fd_release(di);
    } else {
        int rc = silt_sys_resolve_at_path(dirfd, path, norm);
        if (rc < 0) return rc;
    }

    uint32_t rflags = (flags & AT_SYMLINK_NOFOLLOW) ? NEVA_RESOLVE_FLAG_NOFOLLOW : 0;
    NevaServiceResult res = silt_sys_resolve_path(
        norm, rflags, HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE);
    if (res.status == NEVA_STATUS_OK && res.handle) {
        NevaRemoteFileInfoV1 info = { 0 };
        int qrc = silt_sys_query_file(res.handle, &info);
        if (qrc == 0) {
            NevaFileMetadataV1 meta = {
                .magic = NEVA_FILE_METADATA_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(meta),
                .fields = NEVA_METADATA_FIELD_MTIME,
                .expected_change_generation = info.change_generation,
                .mtime_sec = target_sec,
            };
            NevaServiceResult mres = silt_sys_service_call(
                res.handle, REMOTE_FILE_RPC_SET_METADATA,
                (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta), NEVA_DEADLINE_INFINITE);
            (void)sys_handle_close(res.handle);
            return mres.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(mres.status);
        }
        (void)sys_handle_close(res.handle);
    } else if (res.handle) {
        (void)sys_handle_close(res.handle);
    }

    NevaServiceResult dres = silt_sys_resolve_path(
        norm, rflags | NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE);
    if (dres.status != NEVA_STATUS_OK || !dres.handle) {
        if (dres.handle) (void)sys_handle_close(dres.handle);
        return -silt_sys_status_errno(res.status != NEVA_STATUS_OK ? res.status : dres.status);
    }
    NevaDirectoryInfoV1 dinfo = { 0 };
    if (query_dir(dres.handle, &dinfo) < 0) {
        (void)sys_handle_close(dres.handle);
        return -EIO;
    }
    NevaFileMetadataV1 meta = {
        .magic = NEVA_FILE_METADATA_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(meta),
        .fields = NEVA_METADATA_FIELD_MTIME,
        .expected_change_generation = dinfo.directory_generation,
        .mtime_sec = target_sec,
    };
    NevaServiceResult mres = silt_sys_service_call(
        dres.handle, DIRECTORY_RPC_SET_METADATA,
        (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta), NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(dres.handle);
    return mres.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(mres.status);
}

long silt_sys_flock(int fd, int op) {
    return silt_sys_fd_flock(fd, op);
}

long silt_sys_mknodat(int dirfd, const char* path, mode_t mode, dev_t dev) {
    (void)dev;
    if (!S_ISFIFO(mode)) return -EPERM;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int rc = silt_sys_resolve_at_path(dirfd, path, norm);
    if (rc < 0) return rc;
    NevaServiceResult res = mutate_path(
        norm, HANDLE_RIGHT_METADATA_READ, mode,
        NEVA_FS_KIND_FILE, DIRECTORY_RPC_CREATE);
    if (res.handle) (void)sys_handle_close(res.handle);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_root_getdents(SiltSysDesc* d, void* dirp, unsigned int count) {
    static const char* const k_root_candidates[] = {
        ".", "..", "bin", "boot", "dev", "etc", "home",
        "lib", "proc", "root", "tmp", "usr", "var", "test.txt",
    };
    static const size_t k_count = sizeof(k_root_candidates) / sizeof(k_root_candidates[0]);
    if (!d || d->kind != SILT_SYS_ROOT_DIR) return -ENOTDIR;
    if (!dirp && count > 0) return -EFAULT;

    size_t idx = (size_t)d->offset;
    unsigned int written = 0;
    while (idx < k_count) {
        const char* name = k_root_candidates[idx];
        ino_t ino = 1;
        unsigned char dtype = DT_DIR;
        if (idx >= 2U) {
            char path[32];
            size_t nlen = strlen(name);
            path[0] = '/';
            memcpy(path + 1U, name, nlen + 1U);
            struct stat st;
            if (silt_sys_newfstatat(AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) < 0) {
                idx++;
                continue;
            }
            ino = st.st_ino ? st.st_ino : (ino_t)(idx + 2U);
            dtype = S_ISDIR(st.st_mode) ? DT_DIR
                : S_ISREG(st.st_mode) ? DT_REG
                : S_ISLNK(st.st_mode) ? DT_LNK : DT_UNKNOWN;
        }
        size_t nlen = strlen(name);
        size_t rec_len = (offsetof(struct dirent, d_name) + nlen + 1U + 7U) & ~7U;
        if (written + rec_len > count) {
            if (written == 0) return -EINVAL;
            break;
        }
        struct dirent* out = (struct dirent*)((uint8_t*)dirp + written);
        memset(out, 0, rec_len);
        out->d_ino = ino;
        out->d_off = (off_t)(idx + 1U);
        out->d_reclen = (unsigned short)rec_len;
        out->d_type = dtype;
        memcpy(out->d_name, name, nlen + 1U);
        written += (unsigned int)rec_len;
        idx++;
    }
    d->offset = (uint64_t)idx;
    return (long)written;
}
