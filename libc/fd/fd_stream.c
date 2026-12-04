#include "fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

_Static_assert(PIPE_BUF == NEVA_BYTE_STREAM_IO_MAX, "Silt pipe atomic-write contract drift");

int pipe(int descriptors[2]) {
    if (!descriptors) {
        errno = EFAULT;
        return -1;
    }
    silt_fd_initialize();
    // Refuse local exhaustion before asking the kernel for two endpoints.
    // The caller's array is published only after both descriptors exist.
    if (silt_fd_capacity(2) < 0) return -1;
    uint32_t read_handle, write_handle;
    NevaStatus status = sys_byte_stream_create(&read_handle, &write_handle);
    if (status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(status);
        return -1;
    }
    int reader = silt_fd_description_alloc(SILT_DESCRIPTION_PIPE_READ,
        read_handle, HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER,
        O_RDONLY, NULL);
    int writer = silt_fd_description_alloc(SILT_DESCRIPTION_PIPE_WRITE,
        write_handle, HANDLE_RIGHT_RPC | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER,
        O_WRONLY, NULL);
    int read_fd = reader >= 0 ? silt_fd_alloc_from(reader, 0, 0) : -1;
    int write_fd = writer >= 0 ? silt_fd_alloc_from(writer, 0, 0) : -1;
    if (read_fd < 0 || write_fd < 0) {
        if (read_fd >= 0) g_silt_descriptors[read_fd] = (SiltDescriptor){ 0 };
        if (write_fd >= 0) g_silt_descriptors[write_fd] = (SiltDescriptor){ 0 };
        if (reader >= 0) memset(&g_silt_descriptions[reader], 0, sizeof(g_silt_descriptions[reader]));
        if (writer >= 0) memset(&g_silt_descriptions[writer], 0, sizeof(g_silt_descriptions[writer]));
        (void)sys_handle_close(read_handle);
        (void)sys_handle_close(write_handle);
        errno = EMFILE;
        return -1;
    }
    descriptors[0] = read_fd;
    descriptors[1] = write_fd;
    return 0;
}

int silt_fd_stream_io(uint32_t handle, int status_flags, void* buffer,
                      size_t size, int writing) {
    if (!handle) {
        if (writing) {
            (void)raise(SIGPIPE);
            errno = EPIPE;
            return -1;
        }
        return 0;
    }
    int nonblock = (status_flags & O_NONBLOCK) != 0;
    size_t complete = 0;
    uint64_t epoch = sys_signal_epoch();
    while (complete < size) {
        size_t count = size - complete;
        if (count > NEVA_BYTE_STREAM_IO_MAX) count = NEVA_BYTE_STREAM_IO_MAX;
        uint32_t method = writing ? BYTE_STREAM_RPC_WRITE : BYTE_STREAM_RPC_READ;
        uint64_t address = (uintptr_t)buffer + complete;
        int64_t result = (int64_t)sys_rpc(handle, method, address, count);
        if (result == NEVA_STATUS_WOULD_BLOCK) {
            if (nonblock) {
                if (complete) return (int)complete;
                errno = EAGAIN;
                return -1;
            }
            SiltCleanup cleanup;
            uint32_t mask = silt_cleanup_begin(&cleanup);
            int64_t snapshot = (int64_t)sys_rpc(handle,
                BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
            if (snapshot > 0 && snapshot <= UINT32_MAX) {
                snapshot = silt_cleanup_adopt(&cleanup, (uint32_t)snapshot);
            }
            silt_cleanup_ready(mask);
            if (snapshot <= 0 || snapshot > UINT32_MAX) {
                silt_cleanup_end(&cleanup);
                errno = snapshot < 0 ? silt_fd_status_errno((NevaStatus)snapshot) : EIO;
                return complete ? (int)complete : -1;
            }
            uint32_t event = (uint32_t)snapshot;
            // Subscribe, then retry: progress or peer death between the first
            // attempt and subscription must not become a lost wakeup.
            result = (int64_t)sys_rpc(handle, method, address, count);
            if (result == NEVA_STATUS_WOULD_BLOCK) {
                NevaStatus status = sys_event_wait_epoch(event, NEVA_DEADLINE_INFINITE, epoch);
                silt_cleanup_end(&cleanup);
                if (status == NEVA_STATUS_OK) continue;
                errno = status == NEVA_STATUS_INTERRUPTED || status == NEVA_STATUS_CANCELLED
                    ? EINTR : silt_fd_status_errno(status);
                return complete ? (int)complete : -1;
            }
            silt_cleanup_end(&cleanup);
        }
        if (result < 0) {
            if (writing && result == NEVA_STATUS_PEER_CLOSED) {
                (void)raise(SIGPIPE);
                errno = EPIPE;
            } else {
                errno = silt_fd_status_errno((NevaStatus)result);
            }
            return complete ? (int)complete : -1;
        }
        if (!writing) return (int)result;
        complete += (size_t)result;
    }
    return (int)complete;
}

int silt_fd_pipe_io(SiltOpenDescription* description, void* buffer, size_t size,
                    int writing) {
    return silt_fd_stream_io(description->handle, description->status_flags,
                             buffer, size, writing);
}

int silt_descriptors_create_socketpair(int flags, int sv[2]) {
    if (!sv) {
        errno = EFAULT;
        return -1;
    }
    silt_fd_initialize();
    if (silt_fd_capacity(2) < 0) return -1;
    uint32_t a_rd = 0, a_wr = 0, b_rd = 0, b_wr = 0;
    NevaStatus status = sys_byte_stream_create(&a_rd, &a_wr);
    if (status != NEVA_STATUS_OK) {
        errno = silt_fd_status_errno(status);
        return -1;
    }
    status = sys_byte_stream_create(&b_rd, &b_wr);
    if (status != NEVA_STATUS_OK) {
        (void)sys_handle_close(a_rd);
        (void)sys_handle_close(a_wr);
        errno = silt_fd_status_errno(status);
        return -1;
    }
    int status_flags = O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int fd_flags = (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    uint32_t rights = HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER;
    int d0 = silt_fd_description_alloc(SILT_DESCRIPTION_SOCKETPAIR, a_rd, rights, status_flags, NULL);
    int d1 = silt_fd_description_alloc(SILT_DESCRIPTION_SOCKETPAIR, b_rd, rights, status_flags, NULL);
    if (d0 >= 0) g_silt_descriptions[d0].aux_handle = b_wr;
    if (d1 >= 0) g_silt_descriptions[d1].aux_handle = a_wr;
    int fd0 = d0 >= 0 ? silt_fd_alloc_from(d0, 0, fd_flags) : -1;
    int fd1 = d1 >= 0 ? silt_fd_alloc_from(d1, 0, fd_flags) : -1;
    if (fd0 < 0 || fd1 < 0) {
        if (fd0 >= 0) g_silt_descriptors[fd0] = (SiltDescriptor){ 0 };
        if (fd1 >= 0) g_silt_descriptors[fd1] = (SiltDescriptor){ 0 };
        if (d0 >= 0) memset(&g_silt_descriptions[d0], 0, sizeof(g_silt_descriptions[d0]));
        if (d1 >= 0) memset(&g_silt_descriptions[d1], 0, sizeof(g_silt_descriptions[d1]));
        (void)sys_handle_close(a_rd);
        (void)sys_handle_close(a_wr);
        (void)sys_handle_close(b_rd);
        (void)sys_handle_close(b_wr);
        errno = EMFILE;
        return -1;
    }
    silt_fd_sync_cloexec(d0);
    silt_fd_sync_cloexec(d1);
    sv[0] = fd0;
    sv[1] = fd1;
    return 0;
}

int silt_descriptor_is_socketpair(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    return description && description->kind == SILT_DESCRIPTION_SOCKETPAIR;
}

int silt_descriptor_socketpair_shutdown(int descriptor, int how) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (description->kind != SILT_DESCRIPTION_SOCKETPAIR) return 1;
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) {
        errno = EINVAL;
        return -1;
    }
    if ((how == SHUT_RD || how == SHUT_RDWR) && description->handle) {
        (void)sys_handle_close(description->handle);
        description->handle = 0;
    }
    if ((how == SHUT_WR || how == SHUT_RDWR) && description->aux_handle) {
        (void)sys_handle_close(description->aux_handle);
        description->aux_handle = 0;
    }
    return 0;
}
