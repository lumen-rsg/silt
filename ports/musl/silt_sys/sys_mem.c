#include "silt_sys_internal.h"

#include <string.h>
#include <sys/mman.h>

typedef struct {
    int in_use;
    char name[NEVA_FS_PATH_MAX + 1U];
    uint32_t handle;
    uint64_t size_bytes;
} SiltSysShmEntry;

static SiltSysShmEntry g_shm_entries[SILT_SYS_SHM_MAX];

static int find_shm_entry(const char* path) {
    for (uint32_t i = 0; i < SILT_SYS_SHM_MAX; i++) {
        if (g_shm_entries[i].in_use && strcmp(g_shm_entries[i].name, path) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static size_t page_align(size_t n) {
    return (n + USER_PAGE_SIZE - 1U) & ~(size_t)(USER_PAGE_SIZE - 1U);
}

int silt_sys_shm_open_path(const char* path, int flags) {
    if (!path || strlen(path) > NEVA_FS_PATH_MAX) return -ENAMETOOLONG;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;

    int existing = find_shm_entry(path);
    if (existing >= 0) {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
        uint32_t dup_h = sys_handle_dup(
            g_shm_entries[existing].handle,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!dup_h) return -ENOMEM;
        int d = silt_sys_desc_alloc(
            SILT_SYS_SHM, dup_h, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE,
            flags & (O_ACCMODE | O_APPEND | O_NONBLOCK), path);
        if (d < 0) { (void)sys_handle_close(dup_h); return d; }
        g_silt_sys_descs[d].aux_value = g_shm_entries[existing].size_bytes;
        int fd = silt_sys_fd_alloc_from(d, 0, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
        if (fd < 0) { silt_sys_desc_release(d); return fd; }
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }

    if ((flags & O_CREAT) == 0) return -ENOENT;
    int slot = -1;
    for (uint32_t i = 0; i < SILT_SYS_SHM_MAX; i++) {
        if (!g_shm_entries[i].in_use) { slot = (int)i; break; }
    }
    if (slot < 0) return -ENOSPC;

    int64_t vmo_res = sys_vmo_create_anonymous(USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo_res <= 0) return -ENOMEM;
    uint32_t vmo = (uint32_t)vmo_res;
    uint32_t fd_h = sys_handle_dup(
        vmo, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    if (!fd_h) { (void)sys_handle_close(vmo); return -ENOMEM; }

    g_shm_entries[slot] = (SiltSysShmEntry){
        .in_use = 1,
        .handle = vmo,
        .size_bytes = 0,
    };
    strcpy(g_shm_entries[slot].name, path);

    int d = silt_sys_desc_alloc(
        SILT_SYS_SHM, fd_h, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE,
        flags & (O_ACCMODE | O_APPEND | O_NONBLOCK), path);
    if (d < 0) {
        (void)sys_handle_close(fd_h);
        (void)sys_handle_close(vmo);
        g_shm_entries[slot] = (SiltSysShmEntry){ 0 };
        return d;
    }
    g_silt_sys_descs[d].aux_value = 0;
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

int silt_sys_shm_unlink_path(const char* path) {
    int slot = find_shm_entry(path);
    if (slot < 0) return -ENOENT;
    if (g_shm_entries[slot].handle) (void)sys_handle_close(g_shm_entries[slot].handle);
    g_shm_entries[slot] = (SiltSysShmEntry){ 0 };
    return 0;
}

long silt_sys_shm_ftruncate(SiltSysDesc* d, off_t length) {
    if (!d || d->kind != SILT_SYS_SHM || length < 0) return -EINVAL;
    size_t backing = length == 0 ? USER_PAGE_SIZE : page_align((size_t)length);
    int64_t new_vmo_res = sys_vmo_create_anonymous(backing, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (new_vmo_res <= 0) return -ENOMEM;
    uint32_t new_vmo = (uint32_t)new_vmo_res;

    size_t copy_len = d->aux_value < (uint64_t)length
        ? (size_t)d->aux_value : (size_t)length;
    if (copy_len > 0 && d->handle) {
        size_t old_span = page_align((size_t)d->aux_value);
        int64_t src = sys_mmap_raw(
            NULL, old_span, VM_PROT_READ, VM_MAP_SHARED | VM_MAP_DONTFORK,
            d->handle, 0);
        int64_t dst = sys_mmap_raw(
            NULL, backing, VM_PROT_READ | VM_PROT_WRITE,
            VM_MAP_SHARED | VM_MAP_DONTFORK, new_vmo, 0);
        if (src >= (int64_t)USER_MMAP_BASE && dst >= (int64_t)USER_MMAP_BASE) {
            memcpy((void*)(uintptr_t)dst, (const void*)(uintptr_t)src, copy_len);
        }
        if (dst >= (int64_t)USER_MMAP_BASE) (void)sys_munmap((void*)(uintptr_t)dst, backing);
        if (src >= (int64_t)USER_MMAP_BASE) (void)sys_munmap((void*)(uintptr_t)src, old_span);
    }

    if (d->path[0]) {
        int slot = find_shm_entry(d->path);
        if (slot >= 0) {
            uint32_t reg_dup = sys_handle_dup(
                new_vmo, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
            if (reg_dup) {
                (void)sys_handle_close(g_shm_entries[slot].handle);
                g_shm_entries[slot].handle = reg_dup;
                g_shm_entries[slot].size_bytes = (uint64_t)length;
            }
        }
    }
    if (d->handle) (void)sys_handle_close(d->handle);
    d->handle = new_vmo;
    d->aux_value = (uint64_t)length;
    return 0;
}

long silt_sys_shm_io(SiltSysDesc* d, void* buf, size_t len, int writing,
                     off_t* offset_override) {
    if (!d || d->kind != SILT_SYS_SHM || !d->handle) return -EBADF;
    uint64_t offset = offset_override ? (uint64_t)*offset_override : d->offset;
    if (!writing && offset >= d->aux_value) return 0;
    if (!writing && len > d->aux_value - offset) len = (size_t)(d->aux_value - offset);
    if (len == 0) return 0;

    if (writing && offset + len > d->aux_value) {
        long frc = silt_sys_shm_ftruncate(d, (off_t)(offset + len));
        if (frc < 0) return frc;
    }

    size_t span = page_align((size_t)(offset + len));
    VmProt prot = writing ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
    int64_t mapped = sys_mmap_raw(
        NULL, span, prot, VM_MAP_SHARED | VM_MAP_DONTFORK, d->handle, 0);
    if (mapped < (int64_t)USER_MMAP_BASE) return -ENOMEM;

    if (writing) {
        memcpy((uint8_t*)(uintptr_t)mapped + offset, buf, len);
    } else {
        memcpy(buf, (const uint8_t*)(uintptr_t)mapped + offset, len);
    }
    (void)sys_munmap((void*)(uintptr_t)mapped, span);
    if (!offset_override) d->offset = offset + len;
    return (long)len;
}

long silt_sys_memfd_create(const char* name, unsigned int flags) {
    (void)name;
    if ((flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING)) != 0) return -EINVAL;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
    int64_t vmo_res = sys_vmo_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo_res <= 0) return -ENOMEM;
    uint32_t vmo = (uint32_t)vmo_res;
    int d = silt_sys_desc_alloc(
        SILT_SYS_SHM, vmo, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE, O_RDWR, NULL);
    if (d < 0) { (void)sys_handle_close(vmo); return d; }
    g_silt_sys_descs[d].aux_value = 0;
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & MFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

long silt_sys_mmap(void* addr, size_t len, int prot, int flags, int fd,
                   off_t offset) {
    if (len == 0 || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    size_t aligned = page_align(len);
    VmProt vprot = VM_PROT_NONE;
    if (prot & PROT_READ) vprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vprot |= (VM_PROT_READ | VM_PROT_WRITE);
    if (prot & PROT_EXEC) vprot |= VM_PROT_EXEC;

    uint32_t fixed_flag = (flags & MAP_FIXED_NOREPLACE) ? VM_MAP_FIXED_NOREPLACE : 0;

    if ((flags & MAP_ANONYMOUS) != 0) {
        if ((flags & MAP_PRIVATE) == 0) return -ENOSYS;
        if ((flags & MAP_FIXED) != 0 && addr != NULL) {
            (void)sys_munmap(addr, aligned);
            fixed_flag = VM_MAP_FIXED_NOREPLACE;
        }
        int64_t mapped = sys_mmap_raw(
            addr, aligned, vprot,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT | fixed_flag,
            NEVA_INVALID_HANDLE, 0);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
        }
        return (long)mapped;
    }

    if (offset < 0 || ((uint64_t)offset & (USER_PAGE_SIZE - 1U)) != 0) return -EINVAL;
    uint32_t sharing = (flags & MAP_SHARED) ? VM_MAP_SHARED
        : ((flags & MAP_PRIVATE) ? VM_MAP_PRIVATE : 0);
    if (sharing == 0) return -EINVAL;

    SiltSysDesc* d = silt_sys_fd_get(fd, NULL);
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_SHM && d->handle) {
        int64_t mapped = sys_mmap_raw(
            addr, aligned, vprot, sharing | VM_MAP_INHERIT | fixed_flag,
            d->handle, (uint64_t)offset);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            return mapped == NEVA_STATUS_ACCESS_DENIED ? -EACCES : -ENOMEM;
        }
        return (long)mapped;
    }

    if (d->kind == SILT_SYS_FILE && d->handle
        && (sharing == VM_MAP_PRIVATE || (vprot & VM_PROT_WRITE) == 0)) {
        if ((vprot & VM_PROT_WRITE) == 0) {
            NevaServiceResult pager = sys_service_call(
                d->handle, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            if (pager.status == NEVA_STATUS_OK && pager.handle) {
                NevaServiceResult vmo = sys_service_call(
                    pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT, 0, 0, 0, 0,
                    NEVA_DEADLINE_INFINITE);
                (void)sys_handle_close(pager.handle);
                if (vmo.status == NEVA_STATUS_OK && vmo.handle) {
                    int64_t mapped = sys_mmap_raw(
                        addr, aligned, vprot,
                        VM_MAP_PRIVATE | VM_MAP_INHERIT | fixed_flag,
                        vmo.handle, (uint64_t)offset);
                    (void)sys_handle_close(vmo.handle);
                    if (mapped < (int64_t)USER_MMAP_BASE) return -ENOMEM;
                    return (long)mapped;
                }
            }
        }
        int64_t mapped = sys_mmap_raw(
            addr, aligned, VM_PROT_READ | VM_PROT_WRITE,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT | fixed_flag,
            NEVA_INVALID_HANDLE, 0);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
        }
        long r = silt_sys_pread64(fd, (void*)(uintptr_t)mapped, aligned, offset);
        if (r < 0) {
            (void)sys_munmap((void*)(uintptr_t)mapped, aligned);
            return r;
        }
        if (vprot != (VM_PROT_READ | VM_PROT_WRITE)) {
            (void)sys_mprotect((void*)(uintptr_t)mapped, aligned, vprot);
        }
        return (long)mapped;
    }
    return -EACCES;
}

long silt_sys_munmap(void* addr, size_t len) {
    if (!addr || len == 0 || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    size_t aligned = page_align(len);
    return sys_munmap(addr, aligned) == NEVA_STATUS_OK ? 0 : -EINVAL;
}

long silt_sys_mprotect(void* addr, size_t len, int prot) {
    if (!addr || len == 0 || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    VmProt vprot = 0;
    if (prot & PROT_READ) vprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vprot |= (VM_PROT_READ | VM_PROT_WRITE);
    if (prot & PROT_EXEC) vprot |= VM_PROT_EXEC;
    size_t aligned = page_align(len);
    return sys_mprotect(addr, aligned, vprot) == NEVA_STATUS_OK ? 0 : -EACCES;
}

long silt_sys_msync(void* addr, size_t len, int flags) {
    (void)flags;
    if (!addr || len == 0) return -EINVAL;
    NevaStatus st = sys_msync(addr, len, 0, NEVA_DEADLINE_INFINITE);
    return (st == NEVA_STATUS_INVALID_ARGUMENT || st == NEVA_STATUS_FAULT)
        ? -EINVAL : 0;
}

long silt_sys_madvise(void* addr, size_t len, int advice) {
    (void)addr;
    (void)len;
    (void)advice;
    return 0;
}

long silt_sys_brk(uintptr_t addr) {
    uintptr_t cur = (uintptr_t)sys_sbrk(0);
    if (cur == (uintptr_t)-1) return -ENOMEM;
    if (addr == 0 || addr <= cur) return (long)cur;
    uintptr_t next = (uintptr_t)sys_sbrk((int64_t)(addr - cur));
    if (next == (uintptr_t)-1) return (long)cur;
    return (long)(next + (addr - cur));
}
