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
    uint32_t group = acquire_own_group();
    if (!group) return NEVA_INVALID_HANDLE;
    NevaServiceResult res = sys_service_call(
        catalog.handle, SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER,
        0, 0, group, 0, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(group);
    return res.status == NEVA_STATUS_OK ? res.handle : NEVA_INVALID_HANDLE;
}

static uint32_t pty_open_handle(uint64_t identity, int flags, int master) {
    uint32_t controller = tty_controller_handle();
    if (!controller) return NEVA_INVALID_HANDLE;
    uint32_t group = acquire_own_group();
    if (!group) {
        (void)sys_handle_close(controller);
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
    (void)sys_handle_close(group);
    (void)sys_handle_close(controller);
    return res.status == NEVA_STATUS_OK ? res.handle : NEVA_INVALID_HANDLE;
}

static int pty_query_meta(uint64_t identity, NevaTtyMetadataV1* meta) {
    if (!meta) return -1;
    uint32_t controller = tty_controller_handle();
    if (!controller) return -1;
    NevaServiceResult res = sys_service_call(
        controller, TTY_CONTROLLER_RPC_STAT_SLAVE, (uint64_t)(uintptr_t)meta,
        identity, 0, sizeof(*meta), NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(controller);
    return res.status == NEVA_STATUS_OK ? 0 : -1;
}

static NevaStatus tty_wait_state(uint32_t handle, uint32_t method, uint64_t epoch) {
    NevaServiceResult ev = sys_service_call(
        handle, method, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (ev.status != NEVA_STATUS_OK) return ev.status;
    if (!ev.handle) return NEVA_STATUS_IO;
    NevaStatus st = sys_event_wait_epoch(ev.handle, NEVA_DEADLINE_INFINITE, epoch);
    (void)sys_handle_close(ev.handle);
    return st;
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
    st->st_mode = meta->mode ? meta->mode : (S_IFCHR | 0620);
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
        uint32_t h = pty_open_handle(0, flags, 1);
        if (!h) return -ENODEV;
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
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }
    if (identity != 0) {
        identity = resolve_pty_identity(identity);
        NevaTtyMetadataV1 meta = { 0 };
        if (pty_query_meta(identity, &meta) < 0) return -ENOENT;
        uint32_t h = pty_open_handle(identity, flags, 0);
        if (!h) return -EACCES;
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
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }
    uint32_t tty = pty_open_handle(0, flags, 0);
    SiltSysKind kind = SILT_SYS_PTY_SLAVE;
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC;
    if (!tty) {
        tty = neva_tty_handle();
        kind = SILT_SYS_TTY;
        rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC;
    }
    if (!tty) return -ENXIO;
    int d = silt_sys_desc_alloc(kind, tty, rights, status_flags, path);
    if (d < 0) {
        if (kind == SILT_SYS_PTY_SLAVE) (void)sys_handle_close(tty);
        return d;
    }
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) {
        silt_sys_desc_release(d);
        return fd;
    }
    if (kind == SILT_SYS_PTY_SLAVE) silt_sys_fd_sync_cloexec(d);
    return fd;
}

int silt_sys_tty_is_controlling(uint32_t tty) {
    return tty != NEVA_INVALID_HANDLE && tty == neva_tty_handle();
}

long silt_sys_tty_read(uint32_t tty, void* buf, size_t len, int status_flags) {
    if (!tty) return -ENOTTY;
    if (len == 0) return 0;
    uint8_t* out = (uint8_t*)buf;
    size_t done = 0;
    uint64_t epoch = sys_signal_epoch();
    NevaServiceResult attrs = sys_service_call(
        tty, PTY_SLAVE_RPC_GET_ATTRIBUTES, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    int canonical = (int64_t)attrs.value >= 0
        && (attrs.value & NEVA_TTY_FLAG_CANONICAL) != 0;
    while (done < len) {
        uint32_t group = acquire_own_group();
        NevaServiceResult res = sys_service_call(
            tty, PTY_SLAVE_RPC_READ, 1, 0, group, 0, NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if ((int64_t)res.value > 0) {
            out[done++] = NEVA_TTY_BYTE_DECODE(res.value);
            if (canonical && (res.value & NEVA_TTY_READ_RECORD_END)) break;
            continue;
        }
        if (res.status == NEVA_STATUS_OK) break;
        if (res.status == NEVA_STATUS_WOULD_BLOCK) {
            if (done > 0) break;
            if (status_flags & O_NONBLOCK) return -EAGAIN;
            NevaStatus wst = tty_wait_state(tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, epoch);
            if (wst == NEVA_STATUS_OK || wst == NEVA_STATUS_PEER_RESTARTED) continue;
            return wst == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
        }
        if (res.status == NEVA_STATUS_INTERRUPTED) {
            if (done > 0) break;
            return -EINTR;
        }
        if (done > 0) break;
        return -EIO;
    }
    return (long)done;
}

long silt_sys_tty_write(uint32_t tty, const void* buf, size_t len, int status_flags) {
    if (!tty) return -ENOTTY;
    const uint8_t* bytes = (const uint8_t*)buf;
    size_t sent = 0;
    uint64_t epoch = sys_signal_epoch();
    const size_t max_chunk = NEVA_TTY_IO_MAX / 2U;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > max_chunk) chunk = max_chunk;
        uint8_t payload[NEVA_TTY_IO_MAX];
        memcpy(payload, bytes + sent, chunk);
        uint32_t group = acquire_own_group();
        NevaServiceResult res = sys_service_call(
            tty, PTY_SLAVE_RPC_WRITE, (uint64_t)(uintptr_t)payload, 0, group,
            (uint32_t)chunk, NEVA_DEADLINE_INFINITE);
        if (group) (void)sys_handle_close(group);
        if (res.status == NEVA_STATUS_OK) {
            sent += chunk;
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
        uint8_t payload[NEVA_TTY_IO_MAX];
        uint32_t length = (len - count > sizeof(payload))
            ? (uint32_t)sizeof(payload) : (uint32_t)(len - count);
        if (writing) memcpy(payload, bytes + count, length);
        NevaServiceResult res = sys_service_call(
            master,
            writing ? PTY_MASTER_RPC_WRITE_INPUT : PTY_MASTER_RPC_READ_OUTPUT,
            writing ? (uint64_t)(uintptr_t)payload : 0, 0, 0,
            writing ? length : 0, NEVA_DEADLINE_INFINITE);
        if (writing && (int64_t)res.value > 0 && res.value <= length) {
            count += (size_t)res.value;
            continue;
        }
        if (!writing && (int64_t)res.value > 0) {
            bytes[count++] = NEVA_TTY_BYTE_DECODE(res.value);
            continue;
        }
        if (!writing && res.status == NEVA_STATUS_OK) break;
        if (res.status != NEVA_STATUS_WOULD_BLOCK) {
            if (count > 0) break;
            if (res.status == NEVA_STATUS_PEER_CLOSED) return writing ? -EPIPE : 0;
            return res.status == NEVA_STATUS_INTERRUPTED ? -EINTR : -EIO;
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
            uint32_t group = acquire_own_group();
            if (!group) return -EPERM;
            NevaServiceResult res = sys_service_call(
                tty, PTY_SLAVE_RPC_SET_ATTRIBUTES_V2,
                (uint64_t)(uintptr_t)&nreq, (uint64_t)action,
                group, sizeof(nreq), NEVA_DEADLINE_INFINITE);
            (void)sys_handle_close(group);
            return res.status == NEVA_STATUS_OK ? 0 : -ENOTTY;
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
            NevaServiceResult res = sys_service_call(
                tty, PTY_MASTER_RPC_SET_WINDOW, packed, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            return res.status == NEVA_STATUS_OK ? 0 : -ENOTTY;
        }
        case TIOCGPGRP: {
            pid_t* pgrp = (pid_t*)(uintptr_t)arg;
            if (!pgrp) return -EFAULT;
            NevaServiceResult res = sys_service_call(
                tty, PTY_SLAVE_RPC_GET_FOREGROUND, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE);
            if ((int64_t)res.value < 0) return -ENOTTY;
            *pgrp = (pid_t)res.value;
            return 0;
        }
        case TIOCSPGRP: {
            const pid_t* pgrp = (const pid_t*)(uintptr_t)arg;
            if (!pgrp || *pgrp <= 0) return -EINVAL;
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
