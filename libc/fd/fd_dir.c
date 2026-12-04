#include "fd_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
    uint32_t transfer = directory->mapping != (void*)-1 ? sys_handle_dup(
        directory->shm,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
    NevaDirectoryEnumerateV1 request = {
        .magic = NEVA_DIRECTORY_ENUM_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(request),
        .entry_capacity = NEVA_FS_ENUM_MAX,
        .data_region_handle = transfer,
        .data_length = SILT_IO_BYTES,
        .flags = NEVA_ENUM_FLAG_RESTART,
    };
    NevaServiceResult enumerated = transfer ? sys_service_call(
        directory->handle, DIRECTORY_RPC_ENUMERATE,
        (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
        NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_NO_MEMORY };
    if (transfer) (void)sys_handle_close(transfer);
    if (enumerated.status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(enumerated.status);
        if (directory->mapping && directory->mapping != (void*)-1) {
            (void)sys_shm_unmap(directory->shm);
        } else if (directory->shm) {
            (void)sys_handle_close(directory->shm);
        }
        free(directory);
        return NULL;
    }
    directory->count = request.entry_count;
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
    if (directory->index >= directory->count) return NULL;
    NevaDirectoryEntryV1* entries = (NevaDirectoryEntryV1*)directory->mapping;
    NevaDirectoryEntryV1* entry = &entries[directory->index++];
    if (entry->name_length > NEVA_FS_COMPONENT_MAX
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
    if (directory) directory->index = 0;
}
