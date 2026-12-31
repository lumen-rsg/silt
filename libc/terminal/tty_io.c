#include "terminal_internal.h"

int silt_terminal_error(NevaStatus status) {
    errno = status == NEVA_STATUS_INTERRUPTED ? EINTR
        : status == NEVA_STATUS_ACCESS_DENIED ? EACCES : EIO;
    return -1;
}

NevaStatus silt_terminal_wait_until(uint32_t tty, uint64_t epoch, uint64_t deadline) {
    SiltCleanup cleanup;
    uint32_t mask = silt_cleanup_begin(&cleanup);
    NevaServiceResult event = sys_service_call(tty,
        PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    event.handle = silt_cleanup_adopt(&cleanup, event.handle);
    silt_cleanup_ready(mask);
    NevaStatus status = event.status;
    if (status == NEVA_STATUS_OK) {
        status = event.handle
            ? sys_event_wait_epoch(event.handle, deadline, epoch) : NEVA_STATUS_IO;
    }
    silt_cleanup_end(&cleanup);
    return status;
}

NevaStatus silt_terminal_wait(uint32_t tty, uint64_t epoch) {
    return silt_terminal_wait_until(tty, epoch, NEVA_DEADLINE_INFINITE);
}

static int terminal_is_foreground(uint32_t tty) {
    NevaServiceResult result = sys_service_call(tty, PTY_SLAVE_RPC_GET_FOREGROUND,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    return (int64_t)result.value > 0 && (pid_t)result.value == getpgrp();
}

int silt_tty_read(uint32_t tty, void* buffer, size_t size, int flags) {
    uint8_t* bytes = buffer;
    size_t count = 0;
    uint64_t epoch = sys_signal_epoch();
    NevaServiceResult attributes = sys_service_call(tty, PTY_SLAVE_RPC_GET_ATTRIBUTES,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)attributes.value < 0) return silt_terminal_error(attributes.status);
    int canonical = (attributes.value & NEVA_TTY_FLAG_CANONICAL) != 0;
    NevaServiceResult timing = sys_service_call(tty, PTY_SLAVE_RPC_GET_ATTRIBUTES,
        2, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)timing.value < 0) return silt_terminal_error(timing.status);
    uint32_t minimum = (uint8_t)timing.value;
    uint64_t timeout = (uint8_t)(timing.value >> 8) * 100000000ULL;
    uint64_t deadline = !canonical && !minimum && timeout
        ? silt_monotonic_ns() + timeout : NEVA_DEADLINE_INFINITE;
    SiltCleanup cleanup;
    uint32_t group = silt_group_acquire_guarded(&cleanup, 0);
    while (count < size) {
        size_t chunk = size - count;
        if (chunk > NEVA_SERVICE_PAYLOAD_MAX) chunk = NEVA_SERVICE_PAYLOAD_MAX;
        uint32_t xfer = group ? sys_handle_dup(
            group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
                | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER) : 0;
        // Bulk PTY_SLAVE_RPC_READ (SILT-C18): payload_length > 0 fills bytes+count directly.
        NevaServiceResult result = sys_service_call(tty, PTY_SLAVE_RPC_READ,
            (uint64_t)(uintptr_t)(bytes + count), 1, xfer, (uint32_t)chunk,
            NEVA_DEADLINE_INFINITE);
        if (xfer) (void)sys_handle_close(xfer);
        if ((int64_t)result.value > 0) {
            int record_end = (result.value & NEVA_TTY_READ_RECORD_END) != 0;
            size_t got = (size_t)(result.value & ~(uint64_t)NEVA_TTY_READ_RECORD_END);
            if (got > chunk) got = chunk;
            count += got;
            if (canonical && (record_end || got < chunk)) break;
            if (!canonical) {
                if (minimum == 0) break;
                if (!(flags & O_NONBLOCK) && count >= minimum) break;
                if (timeout) deadline = silt_monotonic_ns() + timeout;
            }
            continue;
        }
        if (result.status == NEVA_STATUS_OK) break;
        if (result.status == NEVA_STATUS_ACCESS_DENIED) {
            if (sys_signal_epoch() != epoch) {
                silt_cleanup_end(&cleanup);
                errno = EINTR;
                return count ? (int)count : -1;
            }
            // A background reader returns here after SIGTTIN is continued.
            // Ignored/blocked SIGTTIN must not turn into a busy retry loop.
            if (terminal_is_foreground(tty)) {
                silt_cleanup_end(&cleanup);
                group = silt_group_acquire_guarded(&cleanup, 0);
                continue;
            }
            silt_cleanup_end(&cleanup);
            errno = EIO;
            return count ? (int)count : -1;
        }
        if (result.status == NEVA_STATUS_WOULD_BLOCK) {
            if (flags & O_NONBLOCK) {
                silt_cleanup_end(&cleanup);
                errno = EAGAIN;
                return count ? (int)count : -1;
            }
            if (!canonical && !minimum && (!timeout || count)) {
                silt_cleanup_end(&cleanup);
                return (int)count;
            }
            silt_cleanup_end(&cleanup);
            NevaStatus status = silt_terminal_wait_until(tty, epoch, deadline);
            if (status == NEVA_STATUS_TIMED_OUT && !canonical) return (int)count;
            if (status == NEVA_STATUS_OK || status == NEVA_STATUS_PEER_RESTARTED) {
                group = silt_group_acquire_guarded(&cleanup, 0);
                continue;
            }
            return count ? (int)count : silt_terminal_error(status);
        }
        silt_cleanup_end(&cleanup);
        return count ? (int)count : silt_terminal_error(result.status);
    }
    silt_cleanup_end(&cleanup);
    return (int)count;
}

int silt_tty_write(uint32_t tty, const void* buffer, size_t size, int flags) {
    const uint8_t* bytes = buffer;
    size_t count = 0;
    uint64_t epoch = sys_signal_epoch();
    // Start with 2 KiB chunks; fall back to NEVA_TTY_IO_MAX / 2 if server
    // rejects large writes. PTY_SLAVE_RPC_WRITE never writes back to payload.
    size_t max_chunk = 2048U;
    SiltCleanup cleanup;
    uint32_t group = silt_group_acquire_guarded(&cleanup, 0);
    while (count < size) {
        uint32_t length = size - count > max_chunk
            ? (uint32_t)max_chunk : (uint32_t)(size - count);
        uint32_t xfer = group ? sys_handle_dup(
            group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
                | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER) : 0;
        NevaServiceResult result = sys_service_call(tty, PTY_SLAVE_RPC_WRITE,
            (uint64_t)(uintptr_t)(bytes + count), 0, xfer, length, NEVA_DEADLINE_INFINITE);
        if (xfer) (void)sys_handle_close(xfer);
        if (result.status == NEVA_STATUS_OK) { count += length; continue; }
        if (result.status == NEVA_STATUS_INVALID_ARGUMENT
            && max_chunk > NEVA_TTY_IO_MAX / 2U) {
            max_chunk = NEVA_TTY_IO_MAX / 2U;
            continue;
        }
        // ttyd consumed no bytes when it stopped a background writer. Retry
        // after fg resumes it; interruption of the Event wait stays EINTR.
        if (result.status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch) {
            silt_cleanup_end(&cleanup);
            group = silt_group_acquire_guarded(&cleanup, 0);
            continue;
        }
        if (result.status == NEVA_STATUS_WOULD_BLOCK) {
            silt_cleanup_end(&cleanup);
            if (flags & O_NONBLOCK) { errno = EAGAIN; return count ? (int)count : -1; }
            NevaStatus status = silt_terminal_wait(tty, epoch);
            if (status == NEVA_STATUS_OK || status == NEVA_STATUS_PEER_RESTARTED) {
                group = silt_group_acquire_guarded(&cleanup, 0);
                continue;
            }
            return count ? (int)count : silt_terminal_error(status);
        }
        silt_cleanup_end(&cleanup);
        return count ? (int)count : silt_terminal_error(result.status);
    }
    silt_cleanup_end(&cleanup);
    return (int)count;
}

NevaStatus silt_tty_set_foreground(uint32_t tty, uint32_t group) {
    NevaProcessGroupInfoV1 info;
    if (!tty || !group || (NevaStatus)(int64_t)sys_rpc(group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    SiltCleanup cleanup;
    uint32_t mask = silt_cleanup_begin(&cleanup);
    (void)silt_cleanup_adopt(&cleanup, sys_handle_dup(group,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER));
    silt_cleanup_ready(mask);
    if (!cleanup.handle) { silt_cleanup_end(&cleanup); return NEVA_STATUS_ACCESS_DENIED; }
    // Same attenuated UART/PTY contract as libneva, with unwind-safe ownership.
    NevaStartupHandleV1 catalog;
    NevaServiceResult query = sys_service_call(tty, PTY_SLAVE_RPC_QUERY,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaServiceResult result;
    if ((int64_t)query.value >= 0 && (query.value & NEVA_TTY_STATE_UART)
        && neva_startup_find("catalog", &catalog) == NEVA_STATUS_OK) {
        result = sys_service_call(catalog.handle, SESSION_CONTROL_RPC_SET_FOREGROUND,
            info.generation, info.session_id, cleanup.handle, 0, NEVA_DEADLINE_INFINITE);
    } else {
        SiltCleanup own_cleanup;
        uint32_t own = silt_group_acquire_guarded(&own_cleanup, 0);
        NevaTtyForegroundClientV1 request = {
            .magic = NEVA_TTY_CONTROL_MAGIC, .version = NEVA_TTY_ABI_VERSION,
            .size = sizeof(request), .caller_group_handle = own,
            .target_group_handle = cleanup.handle,
            .target_generation = info.generation, .session_id = info.session_id,
        };
        result = own ? sys_service_call_pair(tty, PTY_SLAVE_RPC_SET_FOREGROUND_CLIENT,
            (uintptr_t)&request, 0, own, cleanup.handle, sizeof(request), NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_ACCESS_DENIED };
        silt_cleanup_end(&own_cleanup);
    }
    silt_cleanup_end(&cleanup);
    return result.status;
}

int silt_tty_is_controlling(uint32_t tty) {
    if (!tty) return 0;
    SiltCleanup cleanup;
    uint32_t group = silt_group_acquire_guarded(&cleanup, 0);
    NevaProcessGroupInfoV1 own, foreground;
    NevaStatus status = group ? (NevaStatus)(int64_t)sys_rpc(group, PROCESS_GROUP_RPC_QUERY,
        (uintptr_t)&own, sizeof(own)) : NEVA_STATUS_NOT_FOUND;
    if (status == NEVA_STATUS_OK) {
        status = sys_service_call(tty, PTY_SLAVE_RPC_GET_FOREGROUND_INFO,
            (uintptr_t)&foreground, 0, 0, sizeof(foreground), NEVA_DEADLINE_INFINITE).status;
    }
    silt_cleanup_end(&cleanup);
    return status == NEVA_STATUS_OK && own.session_id == foreground.session_id
        && own.job_control_id == foreground.job_control_id;
}

// The descriptor publisher blocks signals around this acquisition transaction.
// Every temporary capability is closed before the returned remote is published.
uint32_t silt_pty_open(uint64_t identity, int flags, int master) {
    NevaStartupHandleV1 catalog;
    if (neva_startup_find("catalog", &catalog) != NEVA_STATUS_OK) { errno = ENXIO; return 0; }
    SiltCleanup first;
    uint32_t group = silt_group_acquire_guarded(&first, 0);
    NevaServiceResult controller = group ? sys_service_call(catalog.handle,
        SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER, 0, 0, group, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_NOT_FOUND };
    silt_cleanup_end(&first);
    if (!controller.handle || controller.status != NEVA_STATUS_OK) { errno = ENXIO; return 0; }
    SiltCleanup second;
    group = silt_group_acquire_guarded(&second, 0);
    NevaServiceResult result = group ? sys_service_call(controller.handle,
        master ? TTY_CONTROLLER_RPC_CREATE_PTY : identity ? TTY_CONTROLLER_RPC_OPEN_SLAVE
            : TTY_CONTROLLER_RPC_OPEN_CONTROLLING,
        master ? NEVA_TTY_CREATE_POSIX : identity, master ? 0
            : ((flags & O_NOCTTY) ? NEVA_TTY_OPEN_NOCTTY : 0)
                | ((flags & O_ACCMODE) != O_WRONLY ? NEVA_TTY_OPEN_READ : 0)
                | ((flags & O_ACCMODE) != O_RDONLY ? NEVA_TTY_OPEN_WRITE : 0),
        group, 0, NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ .status = NEVA_STATUS_NOT_FOUND };
    silt_cleanup_end(&second);
    (void)sys_handle_close(controller.handle);
    if (result.status != NEVA_STATUS_OK || !result.handle) {
        errno = result.status == NEVA_STATUS_ACCESS_DENIED ? EACCES
            : result.status == NEVA_STATUS_LIMIT_REACHED ? ENOSPC
            : result.status == NEVA_STATUS_NO_MEMORY ? ENOMEM : identity ? ENOENT : ENXIO;
        return 0;
    }
    return result.handle;
}

int silt_pty_metadata(uint64_t identity, NevaTtyMetadataV1* metadata) {
    SiltCleanup guard;
    uint32_t mask = silt_cleanup_begin(&guard);
    NevaStartupHandleV1 catalog;
    NevaStatus status = neva_startup_find("catalog", &catalog);
    SiltCleanup group_guard;
    uint32_t group = silt_group_acquire_guarded(&group_guard, 0);
    NevaServiceResult controller = status == NEVA_STATUS_OK && group
        ? sys_service_call(catalog.handle, SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER,
            0, 0, group, 0, NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_NOT_FOUND };
    silt_cleanup_end(&group_guard);
    uint32_t handle = silt_cleanup_adopt(&guard, controller.handle);
    // Identity is carried in arg1 for this payload-bearing controller query.
    status = handle ? sys_service_call(handle, TTY_CONTROLLER_RPC_STAT_SLAVE,
        (uintptr_t)metadata, identity, 0, sizeof(*metadata), NEVA_DEADLINE_INFINITE).status
        : controller.status;
    silt_cleanup_end(&guard);
    silt_cleanup_ready(mask);
    if (status == NEVA_STATUS_OK) return 0;
    errno = status == NEVA_STATUS_NO_MEMORY ? ENOMEM : ENOENT;
    return -1;
}

int silt_pty_io(uint32_t master, void* buffer, size_t size, int flags, int writing) {
    uint8_t* bytes = buffer;
    size_t count = 0;
    uint64_t epoch = sys_signal_epoch();
    while (count < size) {
        uint32_t max_len = writing ? NEVA_TTY_IO_MAX : NEVA_SERVICE_PAYLOAD_MAX;
        uint32_t length = size - count > max_len ? max_len : (uint32_t)(size - count);
        NevaServiceResult result = sys_service_call(master,
            writing ? PTY_MASTER_RPC_WRITE_INPUT : PTY_MASTER_RPC_READ_OUTPUT,
            (uint64_t)(uintptr_t)(bytes + count), 0, 0, length, NEVA_DEADLINE_INFINITE);
        if (writing && (int64_t)result.value > 0 && result.value <= length) {
            count += (size_t)result.value; continue;
        }
        if (!writing && (int64_t)result.value > 0 && result.value <= length) {
            size_t got = (size_t)result.value;
            count += got;
            if (got < length) return (int)count;
            continue;
        }
        if (!writing && result.status == NEVA_STATUS_OK) return (int)count;
        if (result.status != NEVA_STATUS_WOULD_BLOCK) {
            return count ? (int)count : silt_terminal_error(result.status);
        }
        if (count) return (int)count;
        if (flags & O_NONBLOCK) { errno = EAGAIN; return -1; }
        SiltCleanup cleanup;
        uint32_t mask = silt_cleanup_begin(&cleanup);
        NevaServiceResult event = sys_service_call(master, PTY_MASTER_RPC_DUP_STATE_EVENT,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        event.handle = silt_cleanup_adopt(&cleanup, event.handle);
        silt_cleanup_ready(mask);
        NevaStatus status = event.handle ? sys_event_wait_epoch(event.handle,
            NEVA_DEADLINE_INFINITE, epoch) : NEVA_STATUS_IO;
        silt_cleanup_end(&cleanup);
        if (status != NEVA_STATUS_OK) return silt_terminal_error(status);
    }
    return (int)count;
}

NevaStatus silt_controlling_set_foreground(uint32_t group) {
    SiltCleanup cleanup;
    uint32_t mask = silt_cleanup_begin(&cleanup);
    uint32_t tty = silt_cleanup_adopt(&cleanup, silt_pty_open(0, O_RDWR | O_NOCTTY, 0));
    silt_cleanup_ready(mask);
    NevaStatus status = tty ? silt_tty_set_foreground(tty, group) : NEVA_STATUS_NOT_FOUND;
    silt_cleanup_end(&cleanup);
    return status;
}
