#include "fd/fd_internal.h"
#include "libneva.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

void* mmap(void* address, size_t length, int protection, int flags,
           int descriptor, long offset) {
    if (length == 0 || length > SIZE_MAX - (USER_PAGE_SIZE - 1U)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    size_t aligned = (length + USER_PAGE_SIZE - 1U)
        & ~(size_t)(USER_PAGE_SIZE - 1U);
    VmProt prot = VM_PROT_NONE;
    if (protection & PROT_READ) prot |= VM_PROT_READ;
    if (protection & PROT_WRITE) prot |= VM_PROT_WRITE;
    if (protection & PROT_EXEC) prot |= VM_PROT_EXEC;

    if ((flags & MAP_ANONYMOUS) != 0) {
        if ((flags & MAP_PRIVATE) == 0) {
            errno = ENOSYS;
            return MAP_FAILED;
        }
        int64_t mapped = sys_mmap_raw(
            address, aligned, prot,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
            NEVA_INVALID_HANDLE, 0);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
        return (void*)(uintptr_t)mapped;
    }

    if (offset < 0 || ((uint64_t)offset & (USER_PAGE_SIZE - 1U)) != 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    uint32_t sharing = (flags & MAP_SHARED) ? VM_MAP_SHARED
        : ((flags & MAP_PRIVATE) ? VM_MAP_PRIVATE : 0);
    if (sharing == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    SiltOpenDescription* desc = silt_fd_get(descriptor);
    if (!desc) return MAP_FAILED;
    if (desc->kind != SILT_DESCRIPTION_SHM || !desc->handle) {
        errno = EACCES;
        return MAP_FAILED;
    }
    if ((flags & MAP_SHARED) != 0 && (protection & PROT_WRITE) != 0
        && ((desc->status_flags & O_ACCMODE) == O_RDONLY
            || (desc->rights & HANDLE_RIGHT_WRITE) == 0)) {
        errno = EACCES;
        return MAP_FAILED;
    }

    int64_t mapped = sys_mmap_raw(
        address, aligned, prot, sharing | VM_MAP_INHERIT,
        desc->handle, (uint64_t)offset);
    if (mapped < (int64_t)USER_MMAP_BASE) {
        errno = mapped == NEVA_STATUS_ACCESS_DENIED ? EACCES
            : mapped == NEVA_STATUS_NOT_SUPPORTED ? ENOTSUP
            : mapped == NEVA_STATUS_INVALID_ARGUMENT ? EINVAL : ENOMEM;
        return MAP_FAILED;
    }
    return (void*)(uintptr_t)mapped;
}

int munmap(void* address, size_t length) {
    if (!address || length == 0 || length > SIZE_MAX - (USER_PAGE_SIZE - 1U)) {
        errno = EINVAL;
        return -1;
    }
    size_t aligned = (length + USER_PAGE_SIZE - 1U)
        & ~(size_t)(USER_PAGE_SIZE - 1U);
    if (sys_munmap(address, aligned) != NEVA_STATUS_OK) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int msync(void* address, size_t length, int flags) {
    (void)flags;
    if (!address || length == 0) {
        errno = EINVAL;
        return -1;
    }
    NevaStatus st = sys_msync(address, length, 0, NEVA_DEADLINE_INFINITE);
    if (st == NEVA_STATUS_INVALID_ARGUMENT || st == NEVA_STATUS_FAULT) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int mprotect(void* address, size_t length, int protection) {
    if (!address || length == 0 || length > SIZE_MAX - (USER_PAGE_SIZE - 1U)) {
        errno = EINVAL;
        return -1;
    }
    VmProt prot = 0;
    if (protection & PROT_READ) prot |= VM_PROT_READ;
    if (protection & PROT_WRITE) prot |= VM_PROT_WRITE;
    if (protection & PROT_EXEC) prot |= VM_PROT_EXEC;
    size_t aligned = (length + USER_PAGE_SIZE - 1U)
        & ~(size_t)(USER_PAGE_SIZE - 1U);
    if (sys_mprotect(address, aligned, prot) != NEVA_STATUS_OK) {
        errno = EACCES;
        return -1;
    }
    return 0;
}
