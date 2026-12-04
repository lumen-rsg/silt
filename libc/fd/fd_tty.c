#include "fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

int silt_fd_open_terminal(const char* path, int flags, uint64_t identity, int master) {
    SiltCleanup guard;
    uint32_t mask = silt_cleanup_begin(&guard);
    // Recheck after blocking handlers: terminal acquisition must never commit
    // unless the caller can publish its descriptor without another failure.
    if (silt_fd_capacity(1) < 0) {
        silt_cleanup_end(&guard);
        silt_cleanup_ready(mask);
        return -1;
    }
    uint32_t handle = silt_cleanup_adopt(&guard, silt_pty_open(identity, flags, master));
    int descriptor = -1;
    if (handle) {
        int description = silt_fd_description_alloc(master ? SILT_DESCRIPTION_PTY_MASTER : SILT_DESCRIPTION_PTY_SLAVE,
            handle, HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER,
            flags, path);
        if (description >= 0) {
            descriptor = silt_fd_alloc_from(description, 0, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
            guard.handle = 0; // The description owns the reference from here.
            if (descriptor < 0) silt_fd_release_description(description);
            else {
                (void)sys_rpc(handle, REMOTE_OBJECT_RPC_SET_OPEN_FLAGS,
                    (flags & O_NONBLOCK) ? NEVA_REMOTE_OPEN_NONBLOCK : 0, 0);
                silt_fd_sync_cloexec(description);
            }
        }
    }
    silt_cleanup_end(&guard);
    silt_cleanup_ready(mask);
    return descriptor;
}

int silt_fd_pty_path_identity(const char* path, uint64_t* identity) {
    const char* digit = path + 9;
    *identity = 0;
    if (!*digit) { errno = ENOENT; return -1; }
    for (; *digit; digit++) {
        if (*digit < '0' || *digit > '9' || *identity > (UINT64_MAX - (uint32_t)(*digit - '0')) / 10U) {
            errno = ENOENT; return -1;
        }
        *identity = *identity * 10U + (uint32_t)(*digit - '0');
    }
    if (!*identity) { errno = ENOENT; return -1; }
    return 0;
}

void silt_fd_fill_terminal_stat(const NevaTtyMetadataV1* metadata, struct stat* status) {
    memset(status, 0, sizeof(*status));
    status->st_mode = S_IFCHR | metadata->mode;
    status->st_uid = metadata->uid;
    status->st_gid = metadata->gid;
    status->st_ino = (ino_t)metadata->terminal_id;
    status->st_nlink = 1;
}

int isatty(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return 0;
    if (description->kind == SILT_DESCRIPTION_TTY || description->kind == SILT_DESCRIPTION_PTY_SLAVE
        || description->kind == SILT_DESCRIPTION_PTY_MASTER) return 1;
    errno = ENOTTY;
    return 0;
}

int ioctl(int descriptor, unsigned long request, ...) {
    if (!isatty(descriptor)) return -1;
    if (request == TIOCGWINSZ) {
        va_list args;
        va_start(args, request);
        struct winsize* ws = va_arg(args, struct winsize*);
        va_end(args);
        if (!ws) {
            errno = EFAULT;
            return -1;
        }
        ws->ws_row = 24;
        ws->ws_col = 80;
        ws->ws_xpixel = 0;
        ws->ws_ypixel = 0;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

uint32_t silt_descriptor_tty(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return 0;
    if (description->kind == SILT_DESCRIPTION_TTY || description->kind == SILT_DESCRIPTION_PTY_SLAVE)
        return description->handle;
    errno = ENOTTY;
    return 0;
}

int posix_openpt(int flags) { return open("/dev/ptmx", flags); }

static uint32_t pty_master_handle(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return 0;
    if (description->kind != SILT_DESCRIPTION_PTY_MASTER) { errno = EINVAL; return 0; }
    return description->handle;
}

int grantpt(int descriptor) {
    uint32_t master = pty_master_handle(descriptor);
    if (!master) return -1;
    SiltCleanup cleanup;
    uint32_t group = silt_group_acquire_guarded(&cleanup, 0);
    NevaStatus status = sys_service_call(master, PTY_MASTER_RPC_GRANT,
        0, 0, group, 0, NEVA_DEADLINE_INFINITE).status;
    silt_cleanup_end(&cleanup);
    if (status != NEVA_STATUS_OK) { errno = EACCES; return -1; }
    return 0;
}

int unlockpt(int descriptor) {
    uint32_t master = pty_master_handle(descriptor);
    if (!master) return -1;
    if (sys_service_call(master, PTY_MASTER_RPC_UNLOCK, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) { errno = EIO; return -1; }
    return 0;
}

char* ptsname(int descriptor) {
    static char name[40];
    uint32_t master = pty_master_handle(descriptor);
    if (!master) return NULL;
    NevaServiceResult result = sys_service_call(master, PTY_MASTER_RPC_GET_SLAVE_ID,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)result.value <= 0) { errno = EIO; return NULL; }
    snprintf(name, sizeof(name), "/dev/pts/%llu", (unsigned long long)result.value);
    return name;
}

int ttyname_r(int descriptor, char* buf, size_t buflen) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return errno;
    if (!buf) return EINVAL;

    char formatted[40];
    int written = -1;
    if (description->kind == SILT_DESCRIPTION_PTY_SLAVE) {
        NevaTtyMetadataV1 metadata;
        NevaStatus result = sys_service_call(
            description->handle, PTY_SLAVE_RPC_GET_METADATA,
            (uintptr_t)&metadata, 0, 0, sizeof(metadata),
            NEVA_DEADLINE_INFINITE).status;
        if (result != NEVA_STATUS_OK) return silt_fd_status_errno(result);
        written = snprintf(formatted, sizeof(formatted), "/dev/pts/%llu",
                           (unsigned long long)metadata.terminal_id);
    } else if (description->kind == SILT_DESCRIPTION_TTY) {
        written = snprintf(formatted, sizeof(formatted), "/dev/tty");
    } else {
        return ENOTTY;
    }

    if (written < 0 || (size_t)written >= sizeof(formatted)) return ERANGE;
    if ((size_t)written >= buflen) return ERANGE;
    memcpy(buf, formatted, (size_t)written + 1U);
    return 0;
}

char* ttyname(int descriptor) {
    static char name[40];
    int rc = ttyname_r(descriptor, name, sizeof(name));
    if (rc != 0) {
        errno = rc;
        return NULL;
    }
    return name;
}
