#include "silt_sys_internal.h"

#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>

static uint32_t acquire_own_group(void) {
    NevaStartupHandleV1 proc;
    if (neva_startup_find("process", &proc) != NEVA_STATUS_OK || !proc.handle) {
        return NEVA_INVALID_HANDLE;
    }
    int64_t g = (int64_t)sys_rpc(proc.handle, PROCESS_RPC_DUP_GROUP, 0, 0);
    return (g > 0 && g <= UINT32_MAX) ? (uint32_t)g : NEVA_INVALID_HANDLE;
}

static uint32_t tty_controller_handle(void) {
    NevaStartupHandleV1 catalog;
    if (neva_startup_find("catalog", &catalog) != NEVA_STATUS_OK || !catalog.handle) {
        return NEVA_INVALID_HANDLE;
    }
    SiltCleanup cleanup;
    uint32_t group = silt_sys_group_acquire_guarded(&cleanup, 0);
    if (!group) {
        silt_cleanup_end(&cleanup);
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult res = sys_service_call(
        catalog.handle, SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER,
        0, 0, group, 0, NEVA_DEADLINE_INFINITE);
    silt_cleanup_end(&cleanup);
    return res.status == NEVA_STATUS_OK ? res.handle : NEVA_INVALID_HANDLE;
}

static uint32_t pty_open_handle(uint64_t identity, int flags, int master,
                                int* err_out) {
    SiltCleanup ctrl_guard;
    uint32_t mask = silt_cleanup_begin(&ctrl_guard);
    uint32_t controller = silt_cleanup_adopt(&ctrl_guard, tty_controller_handle());
    silt_cleanup_ready(mask);
    if (!controller) {
        silt_cleanup_end(&ctrl_guard);
        if (err_out) *err_out = -ENXIO;
        return NEVA_INVALID_HANDLE;
    }
    SiltCleanup grp_guard;
    uint32_t group = silt_sys_group_acquire_guarded(&grp_guard, 0);
    if (!group) {
        silt_cleanup_end(&grp_guard);
        silt_cleanup_end(&ctrl_guard);
        if (err_out) *err_out = -ENXIO;
        return NEVA_INVALID_HANDLE;
    }
    uint32_t method = master ? TTY_CONTROLLER_RPC_CREATE_PTY
        : (identity ? TTY_CONTROLLER_RPC_OPEN_SLAVE : TTY_CONTROLLER_RPC_OPEN_CONTROLLING);
    uint64_t arg0 = master ? NEVA_TTY_CREATE_POSIX : identity;
    uint64_t arg1 = 0;
    if (!master) {
        if (flags & O_NOCTTY) arg1 |= NEVA_TTY_OPEN_NOCTTY;
        if ((flags & O_ACCMODE) != O_WRONLY) arg1 |= NEVA_TTY_OPEN_READ;
        if ((flags & O_ACCMODE) != O_RDONLY) arg1 |= NEVA_TTY_OPEN_WRITE;
    }
    NevaServiceResult res = sys_service_call(
        controller, method, arg0, arg1, group, 0, NEVA_DEADLINE_INFINITE);
    silt_cleanup_end(&grp_guard);
    silt_cleanup_end(&ctrl_guard);
    if (res.status != NEVA_STATUS_OK || !res.handle) {
        if (err_out) {
            *err_out = res.status == NEVA_STATUS_ACCESS_DENIED ? -EACCES
                : res.status == NEVA_STATUS_LIMIT_REACHED ? -ENOSPC
                : res.status == NEVA_STATUS_NO_MEMORY ? -ENOMEM
                : identity ? -ENOENT : -ENXIO;
        }
        return NEVA_INVALID_HANDLE;
    }
    return res.handle;
}

static int pty_query_meta(uint64_t identity, NevaTtyMetadataV1* meta) {
    if (!meta) return -1;
    SiltCleanup ctrl_guard;
    uint32_t mask = silt_cleanup_begin(&ctrl_guard);
    uint32_t controller = silt_cleanup_adopt(&ctrl_guard, tty_controller_handle());
    silt_cleanup_ready(mask);
    if (!controller) {
        silt_cleanup_end(&ctrl_guard);
        return -1;
    }
    NevaServiceResult res = sys_service_call(
        controller, TTY_CONTROLLER_RPC_STAT_SLAVE, (uint64_t)(uintptr_t)meta,
        identity, 0, sizeof(*meta), NEVA_DEADLINE_INFINITE);
    silt_cleanup_end(&ctrl_guard);
    return res.status == NEVA_STATUS_OK ? 0 : -1;
}

static NevaStatus tty_wait_state_until(uint32_t handle, uint32_t method,
                                       uint64_t epoch, uint64_t deadline) {
    SiltCleanup cleanup;
    uint32_t mask = silt_cleanup_begin(&cleanup);
    NevaServiceResult ev = sys_service_call(
        handle, method, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    ev.handle = silt_cleanup_adopt(&cleanup, ev.handle);
    silt_cleanup_ready(mask);
    NevaStatus st = ev.status;
    if (st == NEVA_STATUS_OK) {
        st = ev.handle ? sys_event_wait_epoch(ev.handle, deadline, epoch)
            : NEVA_STATUS_IO;
    }
    silt_cleanup_end(&cleanup);
    return st;
}

static NevaStatus tty_wait_state(uint32_t handle, uint32_t method, uint64_t epoch) {
    return tty_wait_state_until(handle, method, epoch, NEVA_DEADLINE_INFINITE);
}

int silt_sys_pty_path_identity(const char* path, uint64_t* identity) {
    if (!path || !identity) return -1;
    if (strncmp(path, "/dev/pts/", 9U) != 0 || path[9] == '\0') return -1;
    uint64_t v = 0;
    for (const char* p = path + 9; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        v = v * 10U + (uint64_t)(*p - '0');
    }
    if (v == 0) return -1;
    *identity = v;
    return 0;
}

void silt_sys_fill_terminal_stat(const NevaTtyMetadataV1* meta, struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = meta->terminal_id;
    st->st_mode = S_IFCHR | (meta->mode ? (meta->mode & 07777U) : 0620);
    st->st_nlink = 1;
    st->st_uid = meta->uid;
    st->st_gid = meta->gid;
    st->st_rdev = meta->terminal_id;
    st->st_blksize = 4096;
}

static uint64_t g_known_pty_ids[16];

void silt_sys_pty_record_identity(uint64_t identity) {
    if ((identity >> 32) == 0) return;
    for (size_t i = 0; i < 16; i++) {
        if (g_known_pty_ids[i] == identity) return;
    }
    for (size_t i = 0; i < 16; i++) {
        if (g_known_pty_ids[i] == 0) {
            g_known_pty_ids[i] = identity;
            return;
        }
    }
    g_known_pty_ids[0] = identity;
}

static uint64_t resolve_pty_identity(uint64_t identity) {
    if ((identity >> 32) != 0) return identity;
    for (int i = 0; i < SILT_SYS_DESC_MAX; i++) {
        if ((g_silt_sys_descs[i].kind == SILT_SYS_PTY_MASTER
             || g_silt_sys_descs[i].kind == SILT_SYS_PTY_SLAVE)
            && (uint32_t)g_silt_sys_descs[i].aux_value == (uint32_t)identity) {
            return g_silt_sys_descs[i].aux_value;
        }
    }
    for (size_t i = 0; i < 16; i++) {
        if (g_known_pty_ids[i] != 0
            && (uint32_t)g_known_pty_ids[i] == (uint32_t)identity) {
            return g_known_pty_ids[i];
        }
    }
    return identity;
}

int silt_sys_pty_stat_path(const char* path, struct stat* st) {
    uint64_t id = 0;
    if (silt_sys_pty_path_identity(path, &id) != 0) return 1;
    id = resolve_pty_identity(id);
    NevaTtyMetadataV1 meta = { 0 };
    if (pty_query_meta(id, &meta) < 0) return -ENOENT;
    silt_sys_fill_terminal_stat(&meta, st);
    return 0;
}

int silt_sys_open_terminal(const char* path, int flags, uint64_t identity, int master) {
    int fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int status_flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
    if (master) {
        int err = -ENODEV;
        uint32_t h = pty_open_handle(0, flags, 1, &err);
        if (!h) return err;
        NevaTtyMetadataV1 meta = { 0 };
        NevaServiceResult mres = sys_service_call(
            h, PTY_MASTER_RPC_GET_METADATA, (uint64_t)(uintptr_t)&meta,
            0, 0, sizeof(meta), NEVA_DEADLINE_INFINITE);
        if (mres.status != NEVA_STATUS_OK) {
            (void)sys_handle_close(h);
            return -EIO;
        }
        int d = silt_sys_desc_alloc(
            SILT_SYS_PTY_MASTER, h,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
            status_flags, path);
        if (d < 0) {
            (void)sys_handle_close(h);
            return d;
        }
        g_silt_sys_descs[d].aux_value = meta.terminal_id;
        NevaServiceResult sres = sys_service_call(
            h, PTY_MASTER_RPC_GET_SLAVE_ID, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if ((int64_t)sres.value > 0) {
            g_silt_sys_descs[d].aux_value = sres.value;
        }
        silt_sys_pty_record_identity(g_silt_sys_descs[d].aux_value);
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) {
            silt_sys_desc_release(d);
            return fd;
        }
        (void)sys_rpc(h, REMOTE_OBJECT_RPC_SET_OPEN_FLAGS,
            (flags & O_NONBLOCK) ? NEVA_REMOTE_OPEN_NONBLOCK : 0, 0);
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }
    if (identity != 0) {
        identity = resolve_pty_identity(identity);
        NevaTtyMetadataV1 meta = { 0 };
        if (pty_query_meta(identity, &meta) < 0) return -ENOENT;
        int err = -EACCES;
        uint32_t h = pty_open_handle(identity, flags, 0, &err);
        if (!h) return err;
        int d = silt_sys_desc_alloc(
            SILT_SYS_PTY_SLAVE, h,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
            status_flags, path);
        if (d < 0) {
            (void)sys_handle_close(h);
            return d;
        }
        g_silt_sys_descs[d].aux_value = identity;
        silt_sys_pty_record_identity(identity);
        silt_sys_pty_record_identity(meta.terminal_id);
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) {
            silt_sys_desc_release(d);
            return fd;
        }
        (void)sys_rpc(h, REMOTE_OBJECT_RPC_SET_OPEN_FLAGS,
            (flags & O_NONBLOCK) ? NEVA_REMOTE_OPEN_NONBLOCK : 0, 0);
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }
    int err = -ENXIO;
    uint32_t tty = pty_open_handle(0, flags, 0, &err);
    if (!tty) return err;
    int d = silt_sys_desc_alloc(
        SILT_SYS_PTY_SLAVE, tty,
        HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
        status_flags, path);
    if (d < 0) {
        (void)sys_handle_close(tty);
        return d;
    }
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) {
        silt_sys_desc_release(d);
        return fd;
    }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

int silt_sys_tty_is_controlling(uint32_t tty) {
    if (!tty) return 0;
    SiltCleanup cleanup;
    uint32_t group = silt_sys_group_acquire_guarded(&cleanup, 0);
    NevaProcessGroupInfoV1 own = { 0 }, foreground = { 0 };
    NevaStatus status = group ? (NevaStatus)(int64_t)sys_rpc(
        group, PROCESS_GROUP_RPC_QUERY, (uintptr_t)&own, sizeof(own))
        : NEVA_STATUS_NOT_FOUND;
    if (status == NEVA_STATUS_OK) {
        status = sys_service_call(
            tty, PTY_SLAVE_RPC_GET_FOREGROUND_INFO,
            (uintptr_t)&foreground, 0, 0, sizeof(foreground),
            NEVA_DEADLINE_INFINITE).status;
    }
    silt_cleanup_end(&cleanup);
    return status == NEVA_STATUS_OK
        && own.session_id == foreground.session_id
        && own.job_control_id == foreground.job_control_id;
}

NevaStatus silt_sys_tty_set_foreground(uint32_t tty, uint32_t group) {
    NevaProcessGroupInfoV1 info = { 0 };
    if (!tty || !group || (NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    SiltCleanup cleanup;
    uint32_t mask = silt_cleanup_begin(&cleanup);
    (void)silt_cleanup_adopt(&cleanup, sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER));
    silt_cleanup_ready(mask);
    if (!cleanup.handle) {
        silt_cleanup_end(&cleanup);
        return NEVA_STATUS_ACCESS_DENIED;
    }
    NevaStartupHandleV1 catalog;
    NevaServiceResult query = sys_service_call(
        tty, PTY_SLAVE_RPC_QUERY, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaServiceResult result;
    if ((int64_t)query.value >= 0 && (query.value & NEVA_TTY_STATE_UART)
        && neva_startup_find("catalog", &catalog) == NEVA_STATUS_OK) {
        result = sys_service_call(
            catalog.handle, SESSION_CONTROL_RPC_SET_FOREGROUND,
            info.generation, info.session_id, cleanup.handle, 0,
            NEVA_DEADLINE_INFINITE);
    } else {
        SiltCleanup own_cleanup;
        uint32_t own = silt_sys_group_acquire_guarded(&own_cleanup, 0);
        NevaTtyForegroundClientV1 request = {
            .magic = NEVA_TTY_CONTROL_MAGIC,
            .version = NEVA_TTY_ABI_VERSION,
            .size = sizeof(request),
            .caller_group_handle = own,
            .target_group_handle = cleanup.handle,
            .target_generation = info.generation,
            .session_id = info.session_id,
        };
        result = own ? sys_service_call_pair(
            tty, PTY_SLAVE_RPC_SET_FOREGROUND_CLIENT,
            (uintptr_t)&request, 0, own, cleanup.handle, sizeof(request),
            NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_ACCESS_DENIED };
        silt_cleanup_end(&own_cleanup);
    }
    silt_cleanup_end(&cleanup);
    return result.status;
}

NevaStatus silt_sys_controlling_set_foreground(uint32_t group) {
    SiltCleanup cleanup;
    uint32_t mask = silt_cleanup_begin(&cleanup);
    uint32_t tty = silt_cleanup_adopt(
        &cleanup, pty_open_handle(0, O_RDWR | O_NOCTTY, 0, NULL));
    silt_cleanup_ready(mask);
    NevaStatus status = tty ? silt_sys_tty_set_foreground(tty, group)
        : NEVA_STATUS_NOT_FOUND;
    silt_cleanup_end(&cleanup);
    return status;
}

static int tty_is_fg_self(uint32_t tty) {
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_GET_FOREGROUND, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    return (int64_t)result.value > 0
        && (pid_t)result.value == (pid_t)silt_sys_getpgid(0);
}

static uint32_t tty_dup_own_group_transfer(void) {
    uint32_t base = silt_sys_own_group_handle();
    if (!base) return NEVA_INVALID_HANDLE;
    return sys_handle_dup(
        base, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL
            | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
}

long silt_sys_tty_read(uint32_t tty, void* buf, size_t len, int status_flags) {
    if (!tty) return -ENOTTY;
    if (len == 0) return 0;
    uint8_t* out = (uint8_t*)buf;
    size_t done = 0;
    uint64_t epoch = sys_signal_epoch();
    NevaServiceResult attrs = sys_service_call(
        tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)attrs.value < 0) return -silt_sys_status_errno(attrs.status);
    int canonical = (attrs.value & NEVA_TTY_FLAG_CANONICAL) != 0;
    NevaServiceResult timing = sys_service_call(
        tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 2, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)timing.value < 0) return -silt_sys_status_errno(timing.status);
    uint32_t minimum = (uint8_t)timing.value;
    uint64_t timeout = (uint8_t)(timing.value >> 8) * 100000000ULL;
    uint64_t deadline = !canonical && !minimum && timeout
        ? silt_sys_now_ns() + timeout : NEVA_DEADLINE_INFINITE;

    int refreshed_group = 0;
    while (done < len) {
        // sys_service_call consumes transfer_handle on admission; always dup
        // from the cached process-group handle so g_self_pgroup_handle survives.
        uint32_t group = tty_dup_own_group_transfer();
        size_t chunk = len - done;
        if (chunk > NEVA_SERVICE_PAYLOAD_MAX) chunk = NEVA_SERVICE_PAYLOAD_MAX;
        // Bulk PTY_SLAVE_RPC_READ (SILT-C18): payload_length > 0 fills out+done directly.
        NevaServiceResult res = sys_service_call(
            tty, PTY_SLAVE_RPC_READ, (uint64_t)(uintptr_t)(out + done), 1,
            group, (uint32_t)chunk, NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if ((int64_t)res.value > 0) {
            refreshed_group = 0;
            int record_end = (res.value & NEVA_TTY_READ_RECORD_END) != 0;
            size_t got = (size_t)(res.value & ~(uint64_t)NEVA_TTY_READ_RECORD_END);
            if (got > chunk) got = chunk;
            done += got;
            if (canonical && (record_end || got < chunk)) break;
            if (!canonical) {
                if (minimum == 0) break;
                if (!(status_flags & O_NONBLOCK) && done >= minimum) break;
                if (timeout) deadline = silt_sys_now_ns() + timeout;
            }
            continue;
        }
        if (res.status == NEVA_STATUS_OK) break;
        if (res.status == NEVA_STATUS_ACCESS_DENIED) {
            if (!refreshed_group) {
                refreshed_group = 1;
                silt_sys_own_group_invalidate();
                continue;
            }
            if (sys_signal_epoch() != epoch) {
                return done > 0 ? (long)done : -EINTR;
            }
            if (tty_is_fg_self(tty)) continue;
            return done > 0 ? (long)done : -EIO;
        }
        if (res.status == NEVA_STATUS_WOULD_BLOCK) {
            if (status_flags & O_NONBLOCK) return done > 0 ? (long)done : -EAGAIN;
            if (!canonical && !minimum && (!timeout || done > 0)) return (long)done;
            NevaStatus wst = tty_wait_state_until(
                tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, epoch, deadline);
            if (wst == NEVA_STATUS_TIMED_OUT && !canonical) return (long)done;
            if (wst == NEVA_STATUS_OK || wst == NEVA_STATUS_PEER_RESTARTED) continue;
            return done > 0 ? (long)done
                : (wst == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO);
        }
        if (res.status == NEVA_STATUS_INTERRUPTED) {
            return done > 0 ? (long)done : -EINTR;
        }
        return done > 0 ? (long)done : -EIO;
    }
    return (long)done;
}

long silt_sys_tty_write(uint32_t tty, const void* buf, size_t len, int status_flags) {
    if (!tty) return -ENOTTY;
    const uint8_t* bytes = (const uint8_t*)buf;
    size_t sent = 0;
    uint64_t epoch = sys_signal_epoch();
    size_t max_chunk = 2048U;
    int refreshed_group = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > max_chunk) chunk = max_chunk;
        uint32_t group = tty_dup_own_group_transfer();
        NevaServiceResult res = sys_service_call(
            tty, PTY_SLAVE_RPC_WRITE, (uint64_t)(uintptr_t)(bytes + sent), 0,
            group, (uint32_t)chunk, NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if (res.status == NEVA_STATUS_OK) {
            refreshed_group = 0;
            sent += chunk;
            continue;
        }
        if (res.status == NEVA_STATUS_ACCESS_DENIED && !refreshed_group) {
            refreshed_group = 1;
            silt_sys_own_group_invalidate();
            continue;
        }
        if (res.status == NEVA_STATUS_INVALID_ARGUMENT
            && max_chunk > NEVA_TTY_IO_MAX / 2U) {
            max_chunk = NEVA_TTY_IO_MAX / 2U;
            continue;
        }
        if (res.status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch) {
            continue;
        }
        if (res.status == NEVA_STATUS_WOULD_BLOCK) {
            if (sent > 0) break;
            if (status_flags & O_NONBLOCK) return -EAGAIN;
            NevaStatus wst = tty_wait_state(tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, epoch);
            if (wst == NEVA_STATUS_OK || wst == NEVA_STATUS_PEER_RESTARTED) continue;
            return wst == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
        }
        if (sent > 0) break;
        return res.status == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
    }
    return (long)sent;
}

long silt_sys_pty_io(uint32_t master, void* buf, size_t len, int status_flags,
                     int writing) {
    if (!master) return -EBADF;
    if (len == 0) return 0;
    uint8_t* bytes = (uint8_t*)buf;
    size_t count = 0;
    uint64_t epoch = sys_signal_epoch();
    while (count < len) {
        if (writing) {
            uint32_t length = (len - count > NEVA_TTY_IO_MAX)
                ? (uint32_t)NEVA_TTY_IO_MAX : (uint32_t)(len - count);
            NevaServiceResult res = sys_service_call(
                master, PTY_MASTER_RPC_WRITE_INPUT,
                (uint64_t)(uintptr_t)(bytes + count), 0, 0, length,
                NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value > 0 && res.value <= length) {
                count += (size_t)res.value;
                continue;
            }
            if (res.status != NEVA_STATUS_WOULD_BLOCK) {
                if (count > 0) break;
                if (res.status == NEVA_STATUS_PEER_CLOSED) return -EPIPE;
                return res.status == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
            }
        } else {
            uint32_t length = (len - count > NEVA_SERVICE_PAYLOAD_MAX)
                ? (uint32_t)NEVA_SERVICE_PAYLOAD_MAX : (uint32_t)(len - count);
            NevaServiceResult res = sys_service_call(
                master, PTY_MASTER_RPC_READ_OUTPUT,
                (uint64_t)(uintptr_t)(bytes + count), 0, 0, length,
                NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value > 0 && res.value <= length) {
                size_t got = (size_t)res.value;
                count += got;
                if (got < length) break;
                continue;
            }
            if (res.status == NEVA_STATUS_OK) break;
            if (res.status != NEVA_STATUS_WOULD_BLOCK) {
                if (count > 0) break;
                if (res.status == NEVA_STATUS_PEER_CLOSED) return 0;
                return res.status == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
            }
        }
        if (count > 0) break;
        if (status_flags & O_NONBLOCK) return -EAGAIN;
        NevaStatus wst = tty_wait_state(master, PTY_MASTER_RPC_DUP_STATE_EVENT, epoch);
        if (wst != NEVA_STATUS_OK && wst != NEVA_STATUS_PEER_RESTARTED) {
            return wst == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
        }
    }
    return (long)count;
}

static long tty_control_rpc(uint32_t tty, uint32_t method, uint32_t arg) {
    uint64_t epoch = sys_signal_epoch();
    int refreshed_group = 0;
    for (;;) {
        uint32_t group = tty_dup_own_group_transfer();
        if (!group) return -EPERM;
        NevaStatus status = sys_service_call(
            tty, method, arg, 0, group, 0, NEVA_DEADLINE_INFINITE).status;
        (void)sys_handle_close(group);
        if (status == NEVA_STATUS_ACCESS_DENIED && !refreshed_group) {
            refreshed_group = 1;
            silt_sys_own_group_invalidate();
            continue;
        }
        if (status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch) {
            continue;
        }
        if (status == NEVA_STATUS_WOULD_BLOCK) {
            status = tty_wait_state(tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, epoch);
            if (status == NEVA_STATUS_OK || status == NEVA_STATUS_PEER_RESTARTED) {
                continue;
            }
        }
        if (status == NEVA_STATUS_OK) return 0;
        return status == NEVA_STATUS_INTERRUPTED ? -EINTR
            : status == NEVA_STATUS_ACCESS_DENIED ? -EACCES : -EIO;
    }
}

long silt_sys_tty_ioctl(int fd, SiltSysDesc* d, unsigned long req, long arg) {
    (void)fd;
    if (d->kind != SILT_SYS_TTY && d->kind != SILT_SYS_PTY_SLAVE
        && d->kind != SILT_SYS_PTY_MASTER) {
        return -ENOTTY;
    }
    uint32_t tty = d->handle;
    switch ((uint32_t)req) {
        case TCGETS: {
            struct termios* t = (struct termios*)(uintptr_t)arg;
            if (!t) return -EFAULT;
            NevaServiceResult flags = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            NevaServiceResult controls = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 1, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            NevaServiceResult timing = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 2, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            NevaServiceResult input_flags = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 3, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            if ((int64_t)flags.value < 0 || (int64_t)controls.value < 0
                || (int64_t)timing.value < 0 || (int64_t)input_flags.value < 0) {
                return -ENOTTY;
            }
            memset(t, 0, sizeof(*t));
            if (flags.value & NEVA_TTY_FLAG_CANONICAL) t->c_lflag |= ICANON;
            if (flags.value & NEVA_TTY_FLAG_ECHO) t->c_lflag |= ECHO;
            if (flags.value & NEVA_TTY_FLAG_SIGNALS) t->c_lflag |= ISIG;
            if (flags.value & NEVA_TTY_FLAG_TOSTOP) t->c_lflag |= TOSTOP;
            if (flags.value & NEVA_TTY_FLAG_NOFLSH) t->c_lflag |= NOFLSH;
            if (flags.value & NEVA_TTY_FLAG_ECHO_ERASE) t->c_lflag |= ECHOE;
            if (flags.value & NEVA_TTY_FLAG_ECHO_KILL) t->c_lflag |= ECHOK;
            if (flags.value & NEVA_TTY_FLAG_ECHO_NEWLINE) t->c_lflag |= ECHONL;
            if (flags.value & NEVA_TTY_FLAG_OPOST) t->c_oflag |= OPOST;
            if (flags.value & NEVA_TTY_FLAG_ONLCR) t->c_oflag |= ONLCR;
            if (input_flags.value & 1U) t->c_iflag |= ICRNL;
            if (input_flags.value & 2U) t->c_iflag |= INLCR;
            if (input_flags.value & 4U) t->c_iflag |= IGNCR;
            if (input_flags.value & 8U) t->c_iflag |= ISTRIP;
            t->c_cc[VERASE] = (cc_t)controls.value;
            t->c_cc[VKILL] = (cc_t)(controls.value >> 8);
            t->c_cc[VEOF] = (cc_t)(controls.value >> 16);
            t->c_cc[VINTR] = (cc_t)(controls.value >> 24);
            t->c_cc[VSUSP] = (cc_t)(controls.value >> 32);
            t->c_cc[VQUIT] = (cc_t)(controls.value >> 40);
            t->c_cc[VMIN] = (cc_t)timing.value;
            t->c_cc[VTIME] = (cc_t)(timing.value >> 8);
            return 0;
        }
        case TCSETS:
        case TCSETSW:
        case TCSETSF: {
            const struct termios* t = (const struct termios*)(uintptr_t)arg;
            if (!t) return -EFAULT;
            int action = (req == TCSETS) ? TCSANOW
                : (req == TCSETSW) ? TCSADRAIN : TCSAFLUSH;
            NevaTtyAttributesV2 nreq = {
                .base = {
                    .magic = NEVA_TTY_ATTRIBUTES_MAGIC,
                    .version = 2,
                    .size = sizeof(nreq),
                    .erase = t->c_cc[VERASE],
                    .kill = t->c_cc[VKILL],
                    .eof = t->c_cc[VEOF],
                    .intr = t->c_cc[VINTR],
                    .susp = t->c_cc[VSUSP],
                },
                .minimum = t->c_cc[VMIN],
                .timeout_deciseconds = t->c_cc[VTIME],
                .quit = t->c_cc[VQUIT],
                .input_flags = (uint8_t)(((t->c_iflag & ICRNL) ? 1U : 0U)
                                         | ((t->c_iflag & INLCR) ? 2U : 0U)
                                         | ((t->c_iflag & IGNCR) ? 4U : 0U)
                                         | ((t->c_iflag & ISTRIP) ? 8U : 0U)),
            };
            if (t->c_lflag & ICANON) nreq.base.flags |= NEVA_TTY_FLAG_CANONICAL;
            if (t->c_lflag & ECHO) nreq.base.flags |= NEVA_TTY_FLAG_ECHO;
            if (t->c_lflag & ISIG) nreq.base.flags |= NEVA_TTY_FLAG_SIGNALS;
            if (t->c_lflag & TOSTOP) nreq.base.flags |= NEVA_TTY_FLAG_TOSTOP;
            if (t->c_lflag & NOFLSH) nreq.base.flags |= NEVA_TTY_FLAG_NOFLSH;
            if (t->c_lflag & ECHOE) nreq.base.flags |= NEVA_TTY_FLAG_ECHO_ERASE;
            if (t->c_lflag & ECHOK) nreq.base.flags |= NEVA_TTY_FLAG_ECHO_KILL;
            if (t->c_lflag & ECHONL) nreq.base.flags |= NEVA_TTY_FLAG_ECHO_NEWLINE;
            if (t->c_oflag & OPOST) nreq.base.flags |= NEVA_TTY_FLAG_OPOST;
            if (t->c_oflag & ONLCR) nreq.base.flags |= NEVA_TTY_FLAG_ONLCR;
            uint64_t epoch = sys_signal_epoch();
            for (;;) {
                SiltCleanup cleanup;
                uint32_t group = silt_sys_group_acquire_guarded(&cleanup, 0);
                if (!group) {
                    silt_cleanup_end(&cleanup);
                    return -EPERM;
                }
                NevaStatus status = sys_service_call(
                    tty, PTY_SLAVE_RPC_SET_ATTRIBUTES_V2,
                    (uint64_t)(uintptr_t)&nreq, (uint64_t)action,
                    group, sizeof(nreq), NEVA_DEADLINE_INFINITE).status;
                silt_cleanup_end(&cleanup);
                if (status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch) {
                    continue;
                }
                if (status == NEVA_STATUS_WOULD_BLOCK) {
                    status = tty_wait_state(tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, epoch);
                    if (status == NEVA_STATUS_OK || status == NEVA_STATUS_PEER_RESTARTED) {
                        continue;
                    }
                }
                if (status == NEVA_STATUS_OK) return 0;
                return status == NEVA_STATUS_INTERRUPTED ? -EINTR
                    : status == NEVA_STATUS_ACCESS_DENIED ? -EACCES : -EIO;
            }
        }
        case TCFLSH: {
            if (arg < TCIFLUSH || arg > TCIOFLUSH) return -EINVAL;
            return tty_control_rpc(tty, PTY_SLAVE_RPC_FLUSH, (uint32_t)arg + 1U);
        }
        case TCSBRK: {
            if (arg != 0) return tty_control_rpc(tty, PTY_SLAVE_RPC_DRAIN, 0);
            return 0;
        }
        case TIOCGWINSZ: {
            struct winsize* ws = (struct winsize*)(uintptr_t)arg;
            if (!ws) return -EFAULT;
            NevaServiceResult res = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_WINDOW, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value > 0) {
                ws->ws_row = (unsigned short)(res.value >> 32);
                ws->ws_col = (unsigned short)res.value;
            } else {
                ws->ws_row = 24;
                ws->ws_col = 80;
            }
            ws->ws_xpixel = 0;
            ws->ws_ypixel = 0;
            return 0;
        }
        case TIOCSWINSZ: {
            const struct winsize* ws = (const struct winsize*)(uintptr_t)arg;
            if (!ws) return -EFAULT;
            uint64_t packed = ((uint64_t)ws->ws_row << 32) | ws->ws_col;
            uint32_t method = (d->kind == SILT_SYS_PTY_MASTER)
                ? (uint32_t)PTY_MASTER_RPC_SET_WINDOW
                : (uint32_t)SILT_PTY_SLAVE_RPC_SET_WINDOW;
            NevaServiceResult res = sys_service_call(
                tty, method, packed, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            if (res.status == NEVA_STATUS_OK) return 0;
            return res.status == NEVA_STATUS_INTERRUPTED ? -EINTR
                : res.status == NEVA_STATUS_ACCESS_DENIED ? -EACCES
                : res.status == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EIO;
        }
        case TIOCGPGRP: {
            pid_t* pgrp = (pid_t*)(uintptr_t)arg;
            if (!pgrp) return -EFAULT;
            if (!silt_sys_tty_is_controlling(tty)) return -ENOTTY;
            NevaServiceResult res = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_FOREGROUND, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value < 0) return -ENOTTY;
            *pgrp = (pid_t)res.value;
            return 0;
        }
        case TIOCSPGRP: {
            const pid_t* pgrp = (const pid_t*)(uintptr_t)arg;
            if (!pgrp) return -EFAULT;
            if (!silt_sys_tty_is_controlling(tty)) return -ENOTTY;
            if (*pgrp <= 0) return -EINVAL;
            SiltCleanup cleanup;
            uint32_t group = silt_sys_group_acquire_guarded(&cleanup, *pgrp);
            if (!group) {
                silt_cleanup_end(&cleanup);
                return -EPERM;
            }
            uint64_t epoch = sys_signal_epoch();
            NevaStatus status;
            do {
                status = silt_sys_tty_set_foreground(tty, group);
            } while (status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch);
            silt_cleanup_end(&cleanup);
            if (status == NEVA_STATUS_ACCESS_DENIED) return -EPERM;
            if (status == NEVA_STATUS_INTERRUPTED) return -EINTR;
            return status == NEVA_STATUS_OK ? 0 : -EIO;
        }
        case TIOCGSID: {
            pid_t* sid = (pid_t*)(uintptr_t)arg;
            if (!sid) return -EFAULT;
            if (!silt_sys_tty_is_controlling(tty)) return -ENOTTY;
            long s = silt_sys_getsid(0);
            if (s < 0) return s;
            *sid = (pid_t)s;
            return 0;
        }
        case TIOCGPTN: {
            unsigned int* ptn = (unsigned int*)(uintptr_t)arg;
            if (!ptn) return -EFAULT;
            if (d->kind == SILT_SYS_PTY_MASTER) {
                NevaServiceResult sres = sys_service_call(
                    tty, PTY_MASTER_RPC_GET_SLAVE_ID, 0, 0, 0, 0,
                    NEVA_DEADLINE_INFINITE);
                if ((int64_t)sres.value > 0) {
                    silt_sys_pty_record_identity(sres.value);
                    *ptn = (unsigned int)sres.value;
                    return 0;
                }
            }
            *ptn = (unsigned int)d->aux_value;
            return 0;
        }
        case TIOCSPTLCK: {
            if (d->kind == SILT_SYS_PTY_MASTER) {
                const int* lock = (const int*)(uintptr_t)arg;
                if (lock && *lock == 0) {
                    uint32_t group = acquire_own_group();
                    if (!group) return -EACCES;
                    NevaStatus gst = sys_service_call(
                        tty, PTY_MASTER_RPC_GRANT, 0, 0, group, 0,
                        NEVA_DEADLINE_INFINITE).status;
                    (void)sys_handle_close(group);
                    if (gst != NEVA_STATUS_OK) return -EACCES;
                    NevaStatus ust = sys_service_call(
                        tty, PTY_MASTER_RPC_UNLOCK, 0, 0, 0, 0,
                        NEVA_DEADLINE_INFINITE).status;
                    if (ust != NEVA_STATUS_OK) return -EIO;
                }
            }
            return 0;
        }
        case TIOCSCTTY:
            return 0;
        default:
            return -ENOTTY;
    }
}

__attribute__((visibility("default")))
uint32_t silt_descriptor_tty(int descriptor) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(descriptor, &desc_idx, NULL);
    if (!d) {
        errno = EBADF;
        return 0;
    }
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    silt_sys_fd_release(desc_idx);
    if (kind == SILT_SYS_TTY || kind == SILT_SYS_PTY_SLAVE) {
        return handle;
    }
    errno = ENOTTY;
    return 0;
}

__attribute__((visibility("default")))
int posix_openpt(int flags) {
    long fd = silt_sys_openat(AT_FDCWD, "/dev/ptmx", flags, 0);
    if (fd < 0) {
        errno = (int)(-fd);
        return -1;
    }
    return (int)fd;
}

__attribute__((visibility("default")))
int grantpt(int fd) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) {
        errno = EBADF;
        return -1;
    }
    if (d->kind != SILT_SYS_PTY_MASTER || !d->handle) {
        silt_sys_fd_release(desc_idx);
        errno = EINVAL;
        return -1;
    }
    SiltCleanup cleanup;
    uint32_t group = silt_sys_group_acquire_guarded(&cleanup, 0);
    if (!group) {
        silt_cleanup_end(&cleanup);
        silt_sys_fd_release(desc_idx);
        errno = EACCES;
        return -1;
    }
    NevaStatus gst = sys_service_call(
        d->handle, PTY_MASTER_RPC_GRANT, 0, 0, group, 0,
        NEVA_DEADLINE_INFINITE).status;
    silt_cleanup_end(&cleanup);
    silt_sys_fd_release(desc_idx);
    if (gst != NEVA_STATUS_OK) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
int unlockpt(int fd) {
    int unlock = 0;
    long rc = silt_sys_ioctl(fd, TIOCSPTLCK, (long)(uintptr_t)&unlock);
    if (rc < 0) {
        errno = (int)(-rc);
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
int __ptsname_r(int fd, char* buf, size_t len) {
    unsigned int pty = 0;
    long rc = silt_sys_ioctl(fd, TIOCGPTN, (long)(uintptr_t)&pty);
    if (rc < 0) return (int)(-rc);
    if (!buf) return ERANGE;
    char tmp[32];
    memcpy(tmp, "/dev/pts/", 9U);
    char rev[20];
    size_t rlen = 0;
    unsigned int v = pty;
    do {
        rev[rlen++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v != 0 && rlen < sizeof(rev));
    size_t pos = 9U;
    while (rlen > 0) tmp[pos++] = rev[--rlen];
    tmp[pos] = '\0';
    if (pos >= len) return ERANGE;
    memcpy(buf, tmp, pos + 1U);
    return 0;
}

__attribute__((visibility("default")))
int ptsname_r(int fd, char* buf, size_t len) {
    return __ptsname_r(fd, buf, len);
}
