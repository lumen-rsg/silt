#include "libneva.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

void* mmap(void* address, size_t length, int protection, int flags,
           int descriptor, long offset) {
    (void)descriptor;
    (void)offset;
    if (length == 0) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if ((flags & MAP_ANONYMOUS) == 0 || (flags & MAP_PRIVATE) == 0) {
        errno = ENOSYS;
        return MAP_FAILED;
    }
    if (length > SIZE_MAX - (USER_PAGE_SIZE - 1U)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    size_t aligned = (length + USER_PAGE_SIZE - 1U)
        & ~(size_t)(USER_PAGE_SIZE - 1U);
    VmProt prot = VM_PROT_NONE;
    if (protection & PROT_READ) prot |= VM_PROT_READ;
    if (protection & PROT_WRITE) prot |= VM_PROT_WRITE;
    if (protection & PROT_EXEC) prot |= VM_PROT_EXEC;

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
