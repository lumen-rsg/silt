#include "fd/fd_internal.h"
#include "socket/socket_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>

static int build_shm_path(const char* name, char out[64]) {
    if (!name) {
        errno = EINVAL;
        return -1;
    }
    const char* leaf = name;
    while (*leaf == '/') leaf++;
    if (*leaf == '\0' || strchr(leaf, '/') != NULL) {
        errno = EINVAL;
        return -1;
    }
    size_t len = strlen(leaf);
    if (len > 50U) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(out, "/tmp/.shm.", 10U);
    memcpy(out + 10U, leaf, len + 1U);
    return 0;
}

int memfd_create(const char* name, unsigned int flags) {
    if (!name) {
        errno = EFAULT;
        return -1;
    }
    if ((flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING)) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (silt_fd_capacity(1) < 0) return -1;
    int64_t vmo = sys_vmo_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    if (vmo <= 0 || vmo > UINT32_MAX) {
        errno = ENOMEM;
        return -1;
    }
    int desc = silt_fd_description_alloc(
        SILT_DESCRIPTION_SHM, (uint32_t)vmo,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER,
        O_RDWR, NULL);
    if (desc < 0) {
        (void)sys_handle_close((uint32_t)vmo);
        return -1;
    }
    g_silt_descriptions[desc].aux_value = 0;
    int fd = silt_fd_alloc_from(
        desc, 0, (flags & MFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    silt_fd_sync_cloexec(desc);
    return fd;
}

int shm_open(const char* name, int oflag, mode_t mode) {
    char path[64];
    if (build_shm_path(name, path) < 0) return -1;
    uint32_t ep = silt_tcpip_endpoint();
    if (ep == NEVA_INVALID_HANDLE) {
        errno = ENOSYS;
        return -1;
    }
    if (silt_fd_capacity(1) < 0) return -1;

    uint32_t vmo = NEVA_INVALID_HANDLE;
    uint64_t logical_size = 0;
    if (oflag & O_CREAT) {
        int cflags = O_CREAT | O_WRONLY | ((oflag & O_EXCL) ? O_EXCL : 0);
        int cfd = open(path, cflags, mode ? mode : 0600);
        if (cfd < 0) return -1;

        uint64_t cookie[2] = { 0, 0 };
        if (getrandom(cookie, sizeof(cookie), 0) != (ssize_t)sizeof(cookie)
            || (cookie[0] == 0 && cookie[1] == 0)) {
            cookie[0] = (uint64_t)sys_getpid() ^ 0x53484D31ULL;
            cookie[1] = 0x9E3779B97F4A7C15ULL;
        }
        int64_t created = sys_vmo_create_anonymous(
            USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
            VM_OBJECT_FLAG_RESIZABLE);
        if (created <= 0 || created > UINT32_MAX) {
            close(cfd);
            unlink(path);
            errno = ENOMEM;
            return -1;
        }
        vmo = (uint32_t)created;
        int64_t rc = (int64_t)sys_ipc_call(
            ep, TCPIP_RENDEZVOUS_REGISTER, cookie[0], cookie[1], vmo);
        if (rc != NEVA_STATUS_OK
            || write(cfd, cookie, sizeof(cookie)) != (ssize_t)sizeof(cookie)) {
            if (rc == NEVA_STATUS_OK) {
                (void)sys_ipc_call(
                    ep, TCPIP_RENDEZVOUS_UNREGISTER, cookie[0], cookie[1], 0);
            }
            (void)sys_handle_close(vmo);
            close(cfd);
            unlink(path);
            errno = EIO;
            return -1;
        }
        close(cfd);
    } else {
        int cfd = open(path, O_RDONLY, 0);
        if (cfd < 0) return -1;
        uint64_t cookie[2] = { 0, 0 };
        ssize_t got = read(cfd, cookie, sizeof(cookie));
        close(cfd);
        if (got != (ssize_t)sizeof(cookie)) {
            errno = ENOENT;
            return -1;
        }
        int64_t rc = (int64_t)sys_ipc_call_handle(
            ep, TCPIP_RENDEZVOUS_LOOKUP, cookie[0], cookie[1], 0, &vmo);
        if (rc != NEVA_STATUS_OK || !vmo) {
            errno = ENOENT;
            return -1;
        }
        NevaVmObjectInfoV1 info = { 0 };
        if ((NevaStatus)(int64_t)sys_rpc(
                vmo, VM_OBJECT_RPC_QUERY,
                (uint64_t)(uintptr_t)&info, sizeof(info)) == NEVA_STATUS_OK) {
            logical_size = info.size_bytes;
        }
    }

    int acc = (oflag & O_ACCMODE) == O_RDONLY ? O_RDONLY : O_RDWR;
    int desc = silt_fd_description_alloc(
        SILT_DESCRIPTION_SHM, vmo,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER,
        acc, NULL);
    if (desc < 0) {
        (void)sys_handle_close(vmo);
        return -1;
    }
    g_silt_descriptions[desc].aux_value = logical_size;
    int fd = silt_fd_alloc_from(desc, 0, FD_CLOEXEC);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    silt_fd_sync_cloexec(desc);
    return fd;
}

int shm_unlink(const char* name) {
    char path[64];
    if (build_shm_path(name, path) < 0) return -1;
    int cfd = open(path, O_RDONLY, 0);
    if (cfd < 0) return -1;
    uint64_t cookie[2] = { 0, 0 };
    ssize_t got = read(cfd, cookie, sizeof(cookie));
    close(cfd);
    if (got == (ssize_t)sizeof(cookie)) {
        uint32_t ep = silt_tcpip_endpoint();
        if (ep != NEVA_INVALID_HANDLE) {
            (void)sys_ipc_call(
                ep, TCPIP_RENDEZVOUS_UNREGISTER, cookie[0], cookie[1], 0);
        }
    }
    return unlink(path);
}

int silt_shm_ftruncate(SiltOpenDescription* desc, off_t length) {
    if (!desc || length < 0) {
        errno = EINVAL;
        return -1;
    }
    uint64_t target_pages = length == 0
        ? USER_PAGE_SIZE
        : (((uint64_t)length + USER_PAGE_SIZE - 1U)
           & ~(uint64_t)(USER_PAGE_SIZE - 1U));
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
        desc->handle, VM_OBJECT_RPC_RESIZE, target_pages, 0);
    if (status != NEVA_STATUS_OK) {
        errno = status == NEVA_STATUS_BUSY ? EBUSY : ENOMEM;
        return -1;
    }
    desc->aux_value = (uint64_t)length;
    return 0;
}

ssize_t silt_shm_io(SiltOpenDescription* desc, void* buffer, size_t size,
                    int writing) {
    if (!desc || !desc->handle) {
        errno = EBADF;
        return -1;
    }
    if (size == 0) return 0;
    if (!writing && desc->offset >= desc->aux_value) return 0;
    size_t bounded = size > (size_t)INT_MAX ? (size_t)INT_MAX : size;
    if (!writing && bounded > desc->aux_value - desc->offset) {
        bounded = (size_t)(desc->aux_value - desc->offset);
    }
    if (writing && desc->offset + bounded > desc->aux_value) {
        if (silt_shm_ftruncate(desc, (off_t)(desc->offset + bounded)) < 0) {
            return -1;
        }
    }

    size_t done = 0;
    while (done < bounded) {
        uint64_t pos = desc->offset + done;
        uint64_t page_off = pos & ~(uint64_t)(USER_PAGE_SIZE - 1U);
        size_t in_page = (size_t)(pos - page_off);
        size_t chunk = USER_PAGE_SIZE - in_page;
        if (chunk > bounded - done) chunk = bounded - done;

        int64_t mapped = sys_mmap_raw(
            NULL, USER_PAGE_SIZE,
            writing ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ,
            VM_MAP_SHARED | VM_MAP_DONTFORK, desc->handle, page_off);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            errno = EIO;
            return done > 0 ? (ssize_t)done : -1;
        }
        uint8_t* ptr = (uint8_t*)(uintptr_t)mapped + in_page;
        if (writing) memcpy(ptr, (const uint8_t*)buffer + done, chunk);
        else memcpy((uint8_t*)buffer + done, ptr, chunk);
        (void)sys_munmap((void*)(uintptr_t)mapped, USER_PAGE_SIZE);
        done += chunk;
    }
    desc->offset += done;
    return (ssize_t)done;
}
