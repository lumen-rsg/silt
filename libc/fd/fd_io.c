#include "fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

int silt_fd_query_file(uint32_t handle, NevaRemoteFileInfoV1* info) {
    NevaServiceResult result = sys_service_call(
        handle, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)info,
        0, 0, sizeof(*info), NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(result.status);
        return -1;
    }
    if (info->magic != NEVA_FILE_INFO_MAGIC
        || info->version != NEVA_FILESYSTEM_ABI_VERSION || info->size != sizeof(*info)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int silt_fd_resize_file(uint32_t handle, uint64_t size) {
    NevaRemoteFileInfoV1 info;
    if (silt_fd_query_file(handle, &info) < 0) return -1;
    NevaFileResizeV1 resize = {
        .magic = NEVA_FILE_RESIZE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(resize),
        .byte_size = size,
        .expected_change_generation = info.change_generation,
    };
    NevaServiceResult result = sys_service_call(
        handle, REMOTE_FILE_RPC_RESIZE, (uint64_t)(uintptr_t)&resize,
        0, 0, sizeof(resize), NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(result.status);
        return -1;
    }
    return 0;
}

int silt_fd_open_normalized(const char* path, int flags, mode_t mode) {
    int access = flags & O_ACCMODE;
    if (access != O_RDONLY && access != O_WRONLY && access != O_RDWR) {
        errno = EINVAL;
        return -1;
    }
    // A full descriptor table must not create or truncate the caller's file.
    // Each live description owns at least one descriptor, so this also
    // guarantees a free description slot at this admission check.
    if (silt_fd_capacity(1) < 0) return -1;
    if (strcmp(path, "/dev/ptmx") == 0) {
        if (access != O_RDWR || (flags & ~(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK))) {
            errno = EINVAL; return -1;
        }
        return silt_fd_open_terminal(path, flags, 0, 1);
    }
    if (strcmp(path, "/dev/tty") == 0) return silt_fd_open_terminal(path, flags, 0, 0);
    if (strncmp(path, "/dev/pts/", 9) == 0) {
        uint64_t identity;
        if (silt_fd_pty_path_identity(path, &identity)) return -1;
        return silt_fd_open_terminal(path, flags, identity, 0);
    }
    if (strcmp(path, "/dev/null") == 0
        || strcmp(path, "/dev/urandom") == 0
        || strcmp(path, "/dev/random") == 0
        || strcmp(path, "/dev/zero") == 0) {
        SiltDescriptionKind kind = strcmp(path, "/dev/zero") == 0
            ? SILT_DESCRIPTION_ZERO
            : strcmp(path, "/dev/null") == 0
                ? SILT_DESCRIPTION_NULL
                : SILT_DESCRIPTION_URANDOM;
        uint32_t tty = 0;
        int description = silt_fd_description_alloc(
            kind, tty, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC, flags, path);
        if (description < 0) return -1;
        int descriptor = silt_fd_alloc_from(description, 0,
            (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
        if (descriptor < 0) silt_fd_release_description(description);
        else silt_fd_sync_cloexec(description);
        return descriptor;
    }

    uint32_t rights = HANDLE_RIGHT_METADATA_READ;
    if (flags & O_DIRECTORY) {
        if (access != O_RDONLY) {
            errno = EISDIR;
            return -1;
        }
        rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_METADATA_READ;
    } else {
        if (access == O_RDONLY || access == O_RDWR) rights |= HANDLE_RIGHT_READ_DATA;
        if (access == O_WRONLY || access == O_RDWR) rights |= HANDLE_RIGHT_WRITE_DATA;
    }
    uint32_t resolve_flags = (flags & O_DIRECTORY)
        ? NEVA_RESOLVE_FLAG_DIRECTORY : 0;
    NevaServiceResult result = silt_fd_resolve_path(path, resolve_flags, rights);
    int existed = result.status == NEVA_STATUS_OK;
    if (!existed && (flags & O_DIRECTORY) && result.status == NEVA_STATUS_NOT_FOUND) {
        NevaServiceResult file_probe = silt_fd_resolve_path(path, 0, HANDLE_RIGHT_METADATA_READ);
        if (file_probe.status == NEVA_STATUS_OK && file_probe.handle) {
            (void)sys_handle_close(file_probe.handle);
            errno = ENOTDIR;
            return -1;
        }
    }
    if (!existed && (flags & O_CREAT)) {
        result = silt_fd_mutate_path(path, rights, mode, NEVA_FS_KIND_FILE, DIRECTORY_RPC_CREATE);
    }
    if (result.status != NEVA_STATUS_OK || !result.handle) {
        errno = silt_fd_status_errno(result.status);
        return -1;
    }
    if (existed && (flags & O_CREAT) && (flags & O_EXCL)) {
        (void)sys_handle_close(result.handle);
        errno = EEXIST;
        return -1;
    }
    if ((flags & O_TRUNC) && access != O_RDONLY
        && silt_fd_resize_file(result.handle, 0) < 0) {
        (void)sys_handle_close(result.handle);
        return -1;
    }
    SiltDescriptionKind kind = (flags & O_DIRECTORY)
        ? SILT_DESCRIPTION_DIRECTORY : SILT_DESCRIPTION_FILE;
    int description = silt_fd_description_alloc(
        kind, result.handle, rights, flags, path);
    if (description < 0) {
        (void)sys_handle_close(result.handle);
        return -1;
    }
    if (kind == SILT_DESCRIPTION_DIRECTORY) {
        // Defer writable probe until fstat() actually encounters a directory
        // without HAS_MODE (saves one NAMESPACE_RPC_RESOLVE IPC per opendir).
        g_silt_descriptions[description].dir_writable = 2U;
    }
    int descriptor = silt_fd_alloc_from(description, 0,
        (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (descriptor < 0) silt_fd_release_description(description);
    else silt_fd_sync_cloexec(description);
    return descriptor;
}

int open(const char* path, int flags, ...) {
    silt_fd_initialize();
    mode_t mode = 0666;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(path, normalized) < 0) return -1;
    return silt_fd_open_normalized(normalized, flags, mode);
}

int openat(int directory, const char* path, int flags, ...) {
    silt_fd_initialize();
    mode_t mode = 0666;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = (mode_t)va_arg(arguments, int);
        va_end(arguments);
    }
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_resolve_at_path(directory, path, normalized) < 0) return -1;
    return silt_fd_open_normalized(normalized, flags, mode);
}

#define SILT_FILE_IO_SMALL_BYTES 4096U
#define SILT_FILE_IO_LARGE_BYTES 65536U

static uint32_t g_io_small_shm;
static uint8_t* g_io_small_map;
static int g_io_small_busy;
static uint32_t g_io_large_shm;
static uint8_t* g_io_large_map;
static int g_io_large_busy;

static int remote_io(SiltOpenDescription* description, void* buffer,
                     size_t size, int write_operation) {
    if (size == 0) return 0;
    size_t bounded = size > (size_t)INT_MAX ? (size_t)INT_MAX : size;

    NevaRemoteFileInfoV1 info = { 0 };
    int is_append = write_operation && ((description->status_flags & O_APPEND) != 0);
    if (description->meta_cached && !is_append) {
        info.byte_size = description->cached_size;
        info.change_generation = description->cached_change_gen;
    } else {
        if (silt_fd_query_file(description->handle, &info) < 0) return -1;
        description->cached_size = info.byte_size;
        description->cached_change_gen = info.change_generation;
        description->meta_cached = 1;
    }
    if (!write_operation) {
        if (description->offset >= info.byte_size) return 0;
        uint64_t remaining = info.byte_size - description->offset;
        if (bounded > remaining) bounded = (size_t)remaining;
    } else if (is_append) {
        description->offset = info.byte_size;
    }

    // Inline small-I/O fast path (<= 4040 B): carries data directly in the
    // service call payload, avoiding SHM creation/dup/close overhead.
    if (bounded <= SILT_FILE_IO_INLINE_MAX && !description->no_inline) {
        _Alignas(8) uint8_t inline_buf[NEVA_SERVICE_PAYLOAD_MAX];
        int inline_stale = 0;
        for (;;) {
            if (bounded == 0) return 0;
            NevaFileIoV1* req = (NevaFileIoV1*)inline_buf;
            *req = (NevaFileIoV1){
                .magic = NEVA_FILE_IO_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(*req),
                .offset = description->offset,
                .data_region_handle = 0,
                .data_offset = sizeof(*req),
                .data_length = (uint32_t)bounded,
                .flags = SILT_FILE_IO_FLAG_INLINE,
                .expected_change_generation = info.change_generation,
                .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
            };
            if (write_operation) {
                memcpy(inline_buf + sizeof(*req), buffer, bounded);
            }
            NevaServiceResult ires = sys_service_call(
                description->handle,
                write_operation ? REMOTE_FILE_RPC_WRITE_AT : REMOTE_FILE_RPC_READ_AT,
                (uint64_t)(uintptr_t)inline_buf, 0, 0,
                (uint32_t)(sizeof(*req) + bounded), NEVA_DEADLINE_INFINITE);
            if (ires.status == NEVA_STATUS_OK) {
                if (!write_operation) {
                    memcpy(buffer, inline_buf + sizeof(*req), bounded);
                } else {
                    info.change_generation++;
                }
                description->offset += bounded;
                if (write_operation && description->offset > info.byte_size) {
                    info.byte_size = description->offset;
                }
                description->cached_size = info.byte_size;
                description->cached_change_gen = info.change_generation;
                description->meta_cached = 1;
                return (int)bounded;
            }
            if (ires.status == NEVA_STATUS_STALE && !inline_stale) {
                inline_stale = 1;
                description->meta_cached = 0;
                if (silt_fd_query_file(description->handle, &info) < 0) return -1;
                description->cached_size = info.byte_size;
                description->cached_change_gen = info.change_generation;
                description->meta_cached = 1;
                if (!write_operation) {
                    if (description->offset >= info.byte_size) return 0;
                    uint64_t rem = info.byte_size - description->offset;
                    if (bounded > rem) bounded = (size_t)rem;
                } else if (is_append) {
                    description->offset = info.byte_size;
                }
                continue;
            }
            if (ires.status == NEVA_STATUS_NOT_SUPPORTED
                || ires.status == NEVA_STATUS_INVALID_ARGUMENT) {
                description->no_inline = 1;
                break;
            }
            errno = silt_fd_status_errno(ires.status);
            return -1;
        }
    }

    int use_small = bounded <= SILT_FILE_IO_SMALL_BYTES;
    size_t shm_bytes = use_small ? SILT_FILE_IO_SMALL_BYTES : SILT_FILE_IO_LARGE_BYTES;
    uint32_t* slot_shm = use_small ? &g_io_small_shm : &g_io_large_shm;
    uint8_t** slot_map = use_small ? &g_io_small_map : &g_io_large_map;
    int* slot_busy = use_small ? &g_io_small_busy : &g_io_large_busy;

    uint32_t shm = 0;
    uint8_t* mapping = (void*)-1;
    int using_cached = 0;
    if (!*slot_busy) {
        *slot_busy = 1;
        using_cached = 1;
        if (!*slot_shm || !*slot_map) {
            uint32_t fresh = sys_shm_create(shm_bytes);
            uint8_t* fresh_map = fresh ? (uint8_t*)sys_shm_map(fresh) : (void*)-1;
            if (fresh && fresh_map != (void*)-1) {
                (void)sys_handle_set_flags(fresh, HANDLE_FLAG_CLOEXEC);
                *slot_shm = fresh;
                *slot_map = fresh_map;
            } else {
                if (fresh && fresh_map != (void*)-1) (void)sys_shm_unmap(fresh);
                else if (fresh) (void)sys_handle_close(fresh);
                *slot_busy = 0;
                using_cached = 0;
            }
        }
        if (using_cached) {
            shm = *slot_shm;
            mapping = *slot_map;
        }
    }
    if (!using_cached) {
        shm_bytes = bounded <= SILT_FILE_IO_SMALL_BYTES ? SILT_FILE_IO_SMALL_BYTES
            : (bounded >= SILT_FILE_IO_LARGE_BYTES ? SILT_FILE_IO_LARGE_BYTES
               : ((bounded + 4095U) & ~(size_t)4095U));
        shm = sys_shm_create(shm_bytes);
        mapping = shm ? (uint8_t*)sys_shm_map(shm) : (void*)-1;
        if (!shm || mapping == (void*)-1) {
            if (shm && mapping != (void*)-1) (void)sys_shm_unmap(shm);
            else if (shm) (void)sys_handle_close(shm);
            errno = ENOMEM;
            return -1;
        }
    }

    size_t complete = 0;
    int stale_retried = 0;
    while (complete < bounded) {
        uint32_t chunk = (uint32_t)(bounded - complete);
        if (chunk > shm_bytes) chunk = (uint32_t)shm_bytes;
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            errno = ENOMEM;
            break;
        }
        if (write_operation) memcpy(mapping, (const uint8_t*)buffer + complete, chunk);
        NevaFileIoV1 request = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(request),
            .offset = description->offset,
            .data_region_handle = transfer,
            .data_length = chunk,
            .expected_change_generation = info.change_generation,
            .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
        };
        NevaServiceResult result = sys_service_call(
            description->handle,
            write_operation ? REMOTE_FILE_RPC_WRITE_AT : REMOTE_FILE_RPC_READ_AT,
            (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
            NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(transfer);
        if ((result.status == NEVA_STATUS_STALE
             || (!write_operation && result.status == NEVA_STATUS_INVALID_ARGUMENT))
            && !stale_retried) {
            stale_retried = 1;
            description->meta_cached = 0;
            if (silt_fd_query_file(description->handle, &info) == 0) {
                description->cached_size = info.byte_size;
                description->cached_change_gen = info.change_generation;
                description->meta_cached = 1;
                if (!write_operation) {
                    if (description->offset >= info.byte_size) break;
                    uint64_t rem = info.byte_size - description->offset;
                    if (bounded - complete > rem) bounded = complete + (size_t)rem;
                } else if (is_append) {
                    description->offset = info.byte_size;
                }
                continue;
            }
        }
        if (result.status != NEVA_STATUS_OK) {
            errno = silt_fd_status_errno(result.status);
            if (using_cached) *slot_busy = 0;
            else (void)sys_shm_unmap(shm);
            return complete ? (int)complete : -1;
        }
        stale_retried = 0;
        if (!write_operation) {
            memcpy((uint8_t*)buffer + complete, mapping, chunk);
        } else {
            info.change_generation++;
        }
        description->offset += chunk;
        if (write_operation && description->offset > info.byte_size) {
            info.byte_size = description->offset;
        }
        description->cached_size = info.byte_size;
        description->cached_change_gen = info.change_generation;
        description->meta_cached = 1;
        complete += chunk;
    }

    if (using_cached) *slot_busy = 0;
    else (void)sys_shm_unmap(shm);
    return (int)complete;
}

ssize_t read(int descriptor, void* buffer, size_t size) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (!buffer && size != 0) {
        errno = EFAULT;
        return -1;
    }
    if ((description->status_flags & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        return -1;
    }
    if (description->kind == SILT_DESCRIPTION_NULL) return 0;
    if (description->kind == SILT_DESCRIPTION_ZERO) {
        size_t bounded = size > (size_t)INT_MAX ? (size_t)INT_MAX : size;
        if (bounded) memset(buffer, 0, bounded);
        return (int)bounded;
    }
    if (description->kind == SILT_DESCRIPTION_URANDOM) {
        size_t bounded = size > (size_t)INT_MAX ? (size_t)INT_MAX : size;
        return (int)getrandom(buffer, bounded, 0);
    }
    if (description->kind == SILT_DESCRIPTION_PIPE_READ) {
        return silt_fd_pipe_io(description, buffer, size, 0);
    }
    if (description->kind == SILT_DESCRIPTION_PIPE_WRITE) {
        errno = EBADF;
        return -1;
    }
    if (description->kind == SILT_DESCRIPTION_TTY || description->kind == SILT_DESCRIPTION_PTY_SLAVE) {
        return silt_tty_read(description->handle, buffer, size, description->status_flags);
    }
    if (description->kind == SILT_DESCRIPTION_PTY_MASTER) {
        return silt_pty_io(description->handle, buffer, size, description->status_flags, 0);
    }
    if (description->kind == SILT_DESCRIPTION_SOCKET) {
        return silt_socket_read_id(
            (int)(description->handle - 1U), description->status_flags, buffer, size);
    }
    if (description->kind == SILT_DESCRIPTION_SOCKETPAIR) {
        return silt_fd_stream_io(description->handle, description->status_flags, buffer, size, 0);
    }
    if (description->kind == SILT_DESCRIPTION_SHM) {
        return silt_shm_io(description, buffer, size, 0);
    }
    if (description->kind == SILT_DESCRIPTION_EVENTFD) {
        return silt_eventfd_read(description, buffer, size);
    }
    if (description->kind == SILT_DESCRIPTION_TIMERFD) {
        return silt_timerfd_read(description, buffer, size);
    }
    if (description->kind != SILT_DESCRIPTION_FILE) {
        errno = EISDIR;
        return -1;
    }
    return remote_io(description, buffer, size, 0);
}

ssize_t write(int descriptor, const void* buffer, size_t size) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (!buffer && size != 0) {
        errno = EFAULT;
        return -1;
    }
    if ((description->status_flags & O_ACCMODE) == O_RDONLY) {
        errno = EBADF;
        return -1;
    }
    if (description->kind == SILT_DESCRIPTION_NULL
        || description->kind == SILT_DESCRIPTION_ZERO
        || description->kind == SILT_DESCRIPTION_URANDOM) {
        size_t bounded = size > (size_t)INT_MAX ? (size_t)INT_MAX : size;
        return (int)bounded;
    }
    if (description->kind == SILT_DESCRIPTION_PIPE_WRITE) {
        return silt_fd_pipe_io(description, (void*)buffer, size, 1);
    }
    if (description->kind == SILT_DESCRIPTION_PIPE_READ) {
        errno = EBADF;
        return -1;
    }
    if (description->kind == SILT_DESCRIPTION_TTY || description->kind == SILT_DESCRIPTION_PTY_SLAVE) {
        return silt_tty_write(description->handle, buffer, size, description->status_flags);
    }
    if (description->kind == SILT_DESCRIPTION_PTY_MASTER) {
        return silt_pty_io(description->handle, (void*)buffer, size, description->status_flags, 1);
    }
    if (description->kind == SILT_DESCRIPTION_SOCKET) {
        return silt_socket_write_id(
            (int)(description->handle - 1U), description->status_flags, buffer, size);
    }
    if (description->kind == SILT_DESCRIPTION_SOCKETPAIR) {
        return silt_fd_stream_io(description->aux_handle, description->status_flags,
                                 (void*)buffer, size, 1);
    }
    if (description->kind == SILT_DESCRIPTION_SHM) {
        return silt_shm_io(description, (void*)buffer, size, 1);
    }
    if (description->kind == SILT_DESCRIPTION_EVENTFD) {
        return silt_eventfd_write(description, buffer, size);
    }
    if (description->kind != SILT_DESCRIPTION_FILE) {
        errno = EISDIR;
        return -1;
    }
    return remote_io(description, (void*)buffer, size, 1);
}

off_t lseek(int descriptor, off_t offset, int origin) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return (off_t)-1;
    if (description->kind != SILT_DESCRIPTION_FILE
        && description->kind != SILT_DESCRIPTION_SHM) {
        errno = ESPIPE;
        return (off_t)-1;
    }
    uint64_t base = 0;
    if (origin == SEEK_CUR) base = description->offset;
    else if (origin == SEEK_END) {
        if (description->kind == SILT_DESCRIPTION_SHM) {
            base = description->aux_value;
        } else {
            NevaRemoteFileInfoV1 info;
            if (silt_fd_query_file(description->handle, &info) < 0) return (off_t)-1;
            base = info.byte_size;
        }
    } else if (origin != SEEK_SET) {
        errno = EINVAL;
        return (off_t)-1;
    }
    if (offset < 0 && (uint64_t)(-offset) > base) {
        errno = EINVAL;
        return (off_t)-1;
    }
    uint64_t next = offset < 0 ? base - (uint64_t)(-offset)
                               : base + (uint64_t)offset;
    if (next > (uint64_t)INT64_MAX) {
        errno = EOVERFLOW;
        return (off_t)-1;
    }
    description->offset = next;
    return (off_t)next;
}

int fsync(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (description->kind == SILT_DESCRIPTION_DIRECTORY) return 0;
    if (description->kind != SILT_DESCRIPTION_FILE) { errno = EINVAL; return -1; }
    if ((description->status_flags & O_ACCMODE) == O_RDONLY) return 0;
    NevaServiceResult result = sys_service_call(description->handle, REMOTE_FILE_RPC_SYNC,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK) { errno = silt_fd_status_errno(result.status); return -1; }
    return 0;
}

int fdatasync(int descriptor) {
    return fsync(descriptor);
}

void sync(void) {
}

int truncate(const char* path, off_t length) {
    if (length < 0) { errno = EINVAL; return -1; }
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = ftruncate(fd, length);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

int ftruncate(int descriptor, off_t length) {
    if (length < 0) { errno = EINVAL; return -1; }
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if ((description->status_flags & O_ACCMODE) == O_RDONLY) { errno = EBADF; return -1; }
    if (description->kind == SILT_DESCRIPTION_SHM) {
        return silt_shm_ftruncate(description, length);
    }
    if (description->kind != SILT_DESCRIPTION_FILE) { errno = EINVAL; return -1; }
    description->meta_cached = 0;
    return silt_fd_resize_file(description->handle, (uint64_t)length);
}
