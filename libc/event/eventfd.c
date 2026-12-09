#include "../fd/fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <unistd.h>

static uint64_t read_u64_le(const uint8_t b[8]) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)b[i]) << (i * 8);
    return v;
}

static void write_u64_le(uint8_t b[8], uint64_t v) {
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (i * 8));
}

static int wait_eventfd_change(uint32_t handle, int writing, uint64_t epoch) {
    int64_t ev = (int64_t)sys_rpc(
        handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
    if (ev <= 0 || ev > UINT32_MAX) {
        (void)sys_sleep(1);
        if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
        return 0;
    }
    uint32_t ready_bit = writing ? NEVA_BYTE_STREAM_WRITABLE : NEVA_BYTE_STREAM_READABLE;
    int64_t q = (int64_t)sys_rpc(handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    if (q < 0 || ((uint64_t)q & (ready_bit | NEVA_BYTE_STREAM_PEER_CLOSED)) != 0) {
        (void)sys_handle_close((uint32_t)ev);
        if (sys_signal_epoch() != epoch) { errno = EINTR; return -1; }
        return 0;
    }
    NevaStatus st = sys_event_wait_epoch(
        (uint32_t)ev, NEVA_DEADLINE_INFINITE, epoch);
    (void)sys_handle_close((uint32_t)ev);
    if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

int eventfd(unsigned int initval, int flags) {
    if ((flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK)) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (silt_fd_capacity(1) < 0) return -1;

    uint32_t reader = 0, writer = 0;
    if (sys_byte_stream_create(&reader, &writer) != NEVA_STATUS_OK) {
        errno = ENOMEM;
        return -1;
    }
    if (initval > 0) {
        uint8_t buf[8];
        write_u64_le(buf, (uint64_t)initval);
        if ((int64_t)sys_rpc(writer, BYTE_STREAM_RPC_WRITE,
                             (uint64_t)(uintptr_t)buf, 8) != 8) {
            (void)sys_handle_close(reader);
            (void)sys_handle_close(writer);
            errno = ENOMEM;
            return -1;
        }
    }

    int st_flags = O_RDWR | ((flags & EFD_NONBLOCK) ? O_NONBLOCK : 0);
    int desc = silt_fd_description_alloc(
        SILT_DESCRIPTION_EVENTFD, reader,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        st_flags, NULL);
    if (desc < 0) {
        (void)sys_handle_close(reader);
        (void)sys_handle_close(writer);
        return -1;
    }
    g_silt_descriptions[desc].aux_handle = writer;
    g_silt_descriptions[desc].aux_value = (uint64_t)(flags & EFD_SEMAPHORE);
    int fd = silt_fd_alloc_from(
        desc, 0, (flags & EFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        silt_fd_release_description(desc);
        return -1;
    }
    silt_fd_sync_cloexec(desc);
    return fd;
}

ssize_t silt_eventfd_read(SiltOpenDescription* desc, void* buf, size_t size) {
    if (size < sizeof(uint64_t)) { errno = EINVAL; return -1; }
    if (!buf) { errno = EFAULT; return -1; }
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        uint64_t total = 0;
        uint8_t chunk[8];
        int64_t got = (int64_t)sys_rpc(
            desc->handle, BYTE_STREAM_RPC_READ, (uint64_t)(uintptr_t)chunk, 8);
        if (got == 8) {
            uint64_t val = read_u64_le(chunk);
            if ((desc->aux_value & EFD_SEMAPHORE) != 0) {
                if (val > 1U) {
                    write_u64_le(chunk, val - 1U);
                    (void)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_WRITE,
                                  (uint64_t)(uintptr_t)chunk, 8);
                }
                total = 1U;
            } else {
                total = val;
                while ((int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_READ,
                                        (uint64_t)(uintptr_t)chunk, 8) == 8) {
                    uint64_t more = read_u64_le(chunk);
                    if (total > UINT64_MAX - 1U - more) total = UINT64_MAX - 1U;
                    else total += more;
                }
            }
            write_u64_le((uint8_t*)buf, total);
            return (ssize_t)sizeof(uint64_t);
        }
        if (got != NEVA_STATUS_WOULD_BLOCK) { errno = EIO; return -1; }
        if (desc->status_flags & O_NONBLOCK) { errno = EAGAIN; return -1; }
        if (wait_eventfd_change(desc->handle, 0, epoch) < 0) return -1;
    }
}

ssize_t silt_eventfd_write(SiltOpenDescription* desc, const void* buf,
                           size_t size) {
    if (size < sizeof(uint64_t)) { errno = EINVAL; return -1; }
    if (!buf) { errno = EFAULT; return -1; }
    uint64_t val = read_u64_le((const uint8_t*)buf);
    if (val == UINT64_MAX) { errno = EINVAL; return -1; }
    if (val == 0) return (ssize_t)sizeof(uint64_t);

    uint8_t chunk[8];
    write_u64_le(chunk, val);
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        int64_t rc = (int64_t)sys_rpc(
            desc->aux_handle, BYTE_STREAM_RPC_WRITE,
            (uint64_t)(uintptr_t)chunk, 8);
        if (rc == 8) return (ssize_t)sizeof(uint64_t);
        if (rc != NEVA_STATUS_WOULD_BLOCK) { errno = EIO; return -1; }
        if (desc->status_flags & O_NONBLOCK) { errno = EAGAIN; return -1; }
        if (wait_eventfd_change(desc->aux_handle, 1, epoch) < 0) return -1;
    }
}

int silt_eventfd_poll_ready(SiltOpenDescription* desc, short events,
                            short* revents_out, int* waitable_out) {
    short rev = 0;
    int64_t rq = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    int64_t wq = (int64_t)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_QUERY, 0, 0);
    if (rq >= 0 && ((uint64_t)rq & NEVA_BYTE_STREAM_READABLE) != 0) {
        rev |= (short)(events & (POLLIN | POLLRDNORM));
    }
    if (wq >= 0 && ((uint64_t)wq & NEVA_BYTE_STREAM_WRITABLE) != 0) {
        rev |= (short)(events & (POLLOUT | POLLWRNORM));
    }
    *revents_out = rev;
    *waitable_out = (rev == 0) ? 1 : 0;
    return 0;
}

int eventfd_read(int fd, eventfd_t* value) {
    if (!value) { errno = EFAULT; return -1; }
    return read(fd, value, sizeof(*value)) == (ssize_t)sizeof(*value) ? 0 : -1;
}

int eventfd_write(int fd, eventfd_t value) {
    return write(fd, &value, sizeof(value)) == (ssize_t)sizeof(value) ? 0 : -1;
}
