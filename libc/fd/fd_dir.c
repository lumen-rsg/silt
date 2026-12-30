#include "fd_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int dir_fetch_batch(DIR* directory, int restart) {
    uint32_t transfer = sys_handle_dup(
        directory->shm,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    if (!transfer) {
        errno = ENOMEM;
        return -1;
    }
    uint16_t max_entries = (uint16_t)(SILT_IO_BYTES / sizeof(NevaDirectoryEntryV1));
    if (max_entries > NEVA_FS_ENUM_MAX) max_entries = NEVA_FS_ENUM_MAX;
    NevaDirectoryEnumerateV1 request = {
        .magic = NEVA_DIRECTORY_ENUM_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(request),
        .entry_capacity = max_entries,
        .data_region_handle = transfer,
        .data_length = SILT_IO_BYTES,
        .flags = restart ? NEVA_ENUM_FLAG_RESTART : 0U,
        .cookie = restart ? 0ULL : directory->cookie,
    };
    NevaServiceResult enumerated = sys_service_call(
        directory->handle, DIRECTORY_RPC_ENUMERATE,
        (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(transfer);
    if (enumerated.status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(enumerated.status);
        return -1;
    }
    uint16_t count = request.entry_count;
    if (count > max_entries) count = max_entries;
    directory->count = count;
    directory->index = 0;
    directory->cookie = request.cookie;
    directory->eof = (request.cookie == 0 || count == 0) ? 1U : 0U;
    return 0;
}

DIR* fdopendir(int fd) {
    SiltOpenDescription* description = silt_fd_get(fd);
    if (!description) return NULL;
    if (description->kind != SILT_DESCRIPTION_DIRECTORY) {
        errno = ENOTDIR;
        return NULL;
    }
    DIR* directory = malloc(sizeof(*directory));
    if (!directory) {
        errno = ENOMEM;
        return NULL;
    }
    memset(directory, 0, sizeof(*directory));
    directory->fd = fd;
    directory->handle = description->handle;
    directory->shm = sys_shm_create(SILT_IO_BYTES);
    directory->mapping = directory->shm
        ? (uint8_t*)sys_shm_map(directory->shm) : (void*)-1;
    if (!directory->shm || directory->mapping == (void*)-1) {
        if (directory->shm) (void)sys_handle_close(directory->shm);
        free(directory);
        errno = ENOMEM;
        return NULL;
    }
    if (dir_fetch_batch(directory, 1) < 0) {
        int saved = errno;
        (void)sys_shm_unmap(directory->shm);
        free(directory);
        errno = saved;
        return NULL;
    }
    return directory;
}

int dirfd(DIR* directory) {
    if (!directory) {
        errno = EINVAL;
        return -1;
    }
    return directory->fd;
}

DIR* opendir(const char* path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return NULL;
    DIR* directory = fdopendir(fd);
    if (!directory) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
    }
    return directory;
}

struct dirent* readdir(DIR* directory) {
    if (!directory) {
        errno = EBADF;
        return NULL;
    }
    if (directory->index >= directory->count) {
        if (directory->eof) return NULL;
        if (dir_fetch_batch(directory, 0) < 0) return NULL;
        if (directory->index >= directory->count) return NULL;
    }
    size_t max_entries = SILT_IO_BYTES / sizeof(NevaDirectoryEntryV1);
    if (directory->index >= max_entries) {
        errno = EIO;
        return NULL;
    }
    NevaDirectoryEntryV1* entries = (NevaDirectoryEntryV1*)directory->mapping;
    NevaDirectoryEntryV1* entry = &entries[directory->index++];
    size_t max_name = sizeof(directory->current.d_name) - 1U;
    if (entry->name_length > NEVA_FS_COMPONENT_MAX
        || entry->name_length > max_name
        || entry->name_offset > SILT_IO_BYTES
        || entry->name_length > SILT_IO_BYTES - entry->name_offset) {
        errno = EIO;
        return NULL;
    }
    memset(&directory->current, 0, sizeof(directory->current));
    directory->current.d_ino = entry->object_id;
    directory->current.d_type = entry->kind == NEVA_FS_KIND_DIRECTORY
        ? DT_DIR : entry->kind == NEVA_FS_KIND_FILE ? DT_REG
        : entry->kind == NEVA_FS_KIND_SYMLINK ? DT_LNK : DT_UNKNOWN;
    memcpy(directory->current.d_name, directory->mapping + entry->name_offset,
           entry->name_length);
    directory->current.d_name[entry->name_length] = '\0';
    return &directory->current;
}

int closedir(DIR* directory) {
    if (!directory) {
        errno = EBADF;
        return -1;
    }
    if (directory->mapping && directory->mapping != (void*)-1) {
        (void)sys_shm_unmap(directory->shm);
    } else if (directory->shm) (void)sys_handle_close(directory->shm);
    int rc = 0;
    if (directory->fd >= 0) rc = close(directory->fd);
    free(directory);
    return rc;
}

void rewinddir(DIR* directory) {
    if (!directory) return;
    if (directory->cookie != 0) {
        (void)dir_fetch_batch(directory, 1);
    } else {
        directory->index = 0;
    }
}
