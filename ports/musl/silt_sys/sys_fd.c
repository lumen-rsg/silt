#include "silt_sys_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SILT_SYS_FILE_IO_BYTES       65536U
#define SILT_SYS_FILE_IO_SMALL_BYTES 4096U
#define SILT_FILE_IO_POOL_SLOTS      4U

SiltSysFd g_silt_sys_fds[SILT_SYS_FD_MAX];
SiltSysDesc g_silt_sys_descs[SILT_SYS_DESC_MAX];
int g_silt_sys_fd_ready;
char g_silt_sys_cwd[NEVA_FS_PATH_MAX + 1U] = "/";
char g_silt_sys_exe[NEVA_FS_PATH_MAX + 1U];
mode_t g_silt_sys_umask = 022;
volatile uint32_t g_silt_open_tcp_sockets;
static int g_silt_fd_hi = 3;
static char g_silt_sys_argv0[NEVA_FS_PATH_MAX + 1U];
static volatile int g_silt_sys_exe_resolved;
static SiltSysLock g_self_exe_lock;
static SiltSysLock g_dir_enum_lock;

typedef struct {
    uint32_t handle;
    void* map;
    int in_use;
} SiltFileIoShmSlot;

static SiltSysLock g_file_io_shm_lock;
static SiltFileIoShmSlot g_file_io_shm_pool[SILT_FILE_IO_POOL_SLOTS];
static SiltFileIoShmSlot g_file_io_small_shm_pool[SILT_FILE_IO_POOL_SLOTS];

// Advisory file lock table (POSIX F_SETLK/F_SETLKW/F_GETLK, OFD F_OFD_*,
// and BSD flock()). Coordinates with fsd/vfsd FILE_RPC_LOCK (method 9) for
// real cross-process locking while preserving intra-process thread/OFD
// exclusion and fallback for non-locking synthetic/SHM descriptors.
#define SILT_FILE_LOCK_MAX 256U

#define SILT_REMOTE_FILE_RPC_LOCK       9U
#define SILT_REMOTE_FILE_LOCK_MAGIC     0x314B4C46U
#define SILT_REMOTE_FILE_LOCK_SHARED    1U
#define SILT_REMOTE_FILE_LOCK_EXCLUSIVE 2U
#define SILT_REMOTE_FILE_LOCK_UNLOCK    3U
#define SILT_REMOTE_FILE_LOCK_GETLK     4U
#define SILT_REMOTE_FILE_LOCK_NONBLOCK  (1U << 0)

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t op;
    uint32_t flags;
    uint64_t start;
    uint64_t length;
    uint32_t holder_pid;
    uint32_t holder_op;
} SiltRemoteFileLockReqV1;

_Static_assert(sizeof(SiltRemoteFileLockReqV1) == 40,
               "SiltRemoteFileLockReqV1 layout");

typedef enum {
    SILT_LOCK_NS_POSIX = 1, // F_SETLK* and F_OFD_SETLK* share this namespace
    SILT_LOCK_NS_FLOCK = 2, // BSD flock() namespace
} SiltLockNs;

typedef enum {
    SILT_LOCK_OWNER_POSIX = 1, // owned by PID (coalesced within process)
    SILT_LOCK_OWNER_OFD   = 2, // owned by open file description (desc_idx + 1)
    SILT_LOCK_OWNER_FLOCK = 3, // owned by open file description (desc_idx + 1)
} SiltLockOwnerKind;

typedef struct {
    int in_use;
    SiltLockNs ns;
    SiltLockOwnerKind owner_kind;
    uint64_t owner_id;
    uint64_t vol_id;
    uint64_t obj_id;
    uint64_t start;
    uint64_t end; // inclusive; UINT64_MAX = EOF
    short type;   // F_RDLCK or F_WRLCK
    pid_t pid;
} SiltFileLock;

static SiltFileLock g_file_locks[SILT_FILE_LOCK_MAX];
static SiltSysLock g_file_lock_mtx;
static volatile uint32_t g_file_lock_gen;
static volatile uint32_t g_file_lock_active_count;

static void file_lock_wake_waiters(void) {
    __atomic_fetch_add(&g_file_lock_gen, 1U, __ATOMIC_RELEASE);
    (void)sys_futex((uintptr_t)&g_file_lock_gen,
                    NEVA_FUTEX_WAKE | NEVA_FUTEX_PRIVATE,
                    (uint32_t)INT_MAX, 0, 0, 0);
}

static NevaStatus file_lock_remote_call(uint32_t handle, uint32_t op,
                                        uint32_t flags, uint64_t start,
                                        uint64_t end_incl, uint32_t want_op,
                                        uint32_t* holder_pid_out,
                                        uint32_t* holder_op_out) {
    if (!handle) return NEVA_STATUS_NOT_SUPPORTED;
    uint64_t length = 0;
    if (end_incl != UINT64_MAX) {
        uint64_t span = end_incl - start;
        length = (span == UINT64_MAX) ? 0ULL : (span + 1ULL);
    }
    SiltRemoteFileLockReqV1 req = {
        .magic = SILT_REMOTE_FILE_LOCK_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = (uint16_t)sizeof(req),
        .op = op,
        .flags = flags,
        .start = start,
        .length = length,
        .holder_pid = 0,
        .holder_op = want_op,
    };
    NevaServiceResult res = sys_service_call(
        handle, SILT_REMOTE_FILE_RPC_LOCK, (uint64_t)(uintptr_t)&req,
        0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
    if (holder_pid_out) *holder_pid_out = req.holder_pid;
    if (holder_op_out) *holder_op_out = req.holder_op;
    return res.status;
}

static int file_lock_any_local_overlap_locked(uint64_t vol_id, uint64_t obj_id,
                                              uint64_t start, uint64_t end) {
    for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
        const SiltFileLock* e = &g_file_locks[i];
        if (!e->in_use || e->vol_id != vol_id || e->obj_id != obj_id) continue;
        if (e->start <= end && start <= e->end) return 1;
    }
    return 0;
}

static uint64_t file_lock_path_hash(const char* s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static void file_lock_resolve_id(int desc_idx, SiltSysDesc* d,
                                 uint64_t* vol_out, uint64_t* obj_out) {
    if (d->lock_id_valid) {
        *vol_out = d->lock_vol_id;
        *obj_out = d->lock_obj_id;
        return;
    }
    uint64_t vol = 0;
    uint64_t obj = 0;
    if (d->kind == SILT_SYS_FILE && d->handle) {
        NevaRemoteFileInfoV1 info = { 0 };
        if (silt_sys_query_file(d->handle, &info) == 0 && info.object_id != 0) {
            vol = info.volume_id ? info.volume_id : 1ULL;
            obj = info.object_id;
        }
    } else if (d->kind == SILT_SYS_SHM && d->handle) {
        NevaVmObjectInfoV1 vinfo = { 0 };
        if ((int64_t)sys_rpc(d->handle, VM_OBJECT_RPC_QUERY,
                             (uint64_t)(uintptr_t)&vinfo,
                             sizeof(vinfo)) == NEVA_STATUS_OK
            && vinfo.object_id != 0) {
            vol = 0x53484D00ULL;
            obj = vinfo.object_id;
        }
    }
    if (obj == 0) {
        if (d->path[0]) {
            vol = 0x50415448ULL;
            obj = file_lock_path_hash(d->path);
        } else {
            vol = 0x44455343ULL;
            obj = (uint64_t)(desc_idx + 1);
        }
    }
    d->lock_vol_id = vol;
    d->lock_obj_id = obj;
    d->lock_id_valid = 1;
    *vol_out = vol;
    *obj_out = obj;
}

static int file_locks_conflict(const SiltFileLock* e, SiltLockNs ns,
                               SiltLockOwnerKind owner_kind, uint64_t owner_id,
                               uint64_t vol_id, uint64_t obj_id,
                               uint64_t start, uint64_t end, short type) {
    if (!e->in_use || e->ns != ns) return 0;
    if (e->vol_id != vol_id || e->obj_id != obj_id) return 0;
    if (e->owner_kind == owner_kind && e->owner_id == owner_id) return 0;
    if (e->start > end || start > e->end) return 0;
    return (e->type == F_WRLCK || type == F_WRLCK) ? 1 : 0;
}

static int file_lock_apply_range_locked(SiltLockNs ns,
                                        SiltLockOwnerKind owner_kind,
                                        uint64_t owner_id,
                                        uint64_t vol_id, uint64_t obj_id,
                                        uint64_t start, uint64_t end,
                                        short type, pid_t pid) {
    // Check slot headroom before mutating existing locks owned by this owner
    // (splitting one existing entry + inserting the new entry needs at most 2 slots).
    uint32_t free_slots = 0;
    for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
        if (!g_file_locks[i].in_use) free_slots++;
    }
    if (type != F_UNLCK && free_slots < 2U) {
        return -ENOLCK;
    }
    if (type == F_UNLCK && free_slots < 1U) {
        for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
            const SiltFileLock* e = &g_file_locks[i];
            if (e->in_use && e->ns == ns && e->owner_kind == owner_kind
                && e->owner_id == owner_id && e->vol_id == vol_id
                && e->obj_id == obj_id && e->start < start && e->end > end) {
                return -ENOLCK;
            }
        }
    }

    for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
        SiltFileLock* e = &g_file_locks[i];
        if (!e->in_use || e->ns != ns || e->owner_kind != owner_kind
            || e->owner_id != owner_id || e->vol_id != vol_id
            || e->obj_id != obj_id) {
            continue;
        }
        if (e->end < start || e->start > end) continue;
        if (start <= e->start && end >= e->end) {
            *e = (SiltFileLock){ 0 };
            __atomic_fetch_sub(&g_file_lock_active_count, 1U, __ATOMIC_RELEASE);
        } else if (start <= e->start) {
            e->start = end + 1ULL;
        } else if (end >= e->end) {
            e->end = start - 1ULL;
        } else {
            uint64_t orig_end = e->end;
            short orig_type = e->type;
            pid_t orig_pid = e->pid;
            e->end = start - 1ULL;
            for (uint32_t j = 0; j < SILT_FILE_LOCK_MAX; j++) {
                if (!g_file_locks[j].in_use) {
                    g_file_locks[j] = (SiltFileLock){
                        .in_use = 1,
                        .ns = ns,
                        .owner_kind = owner_kind,
                        .owner_id = owner_id,
                        .vol_id = vol_id,
                        .obj_id = obj_id,
                        .start = end + 1ULL,
                        .end = orig_end,
                        .type = orig_type,
                        .pid = orig_pid,
                    };
                    __atomic_fetch_add(&g_file_lock_active_count, 1U, __ATOMIC_RELEASE);
                    break;
                }
            }
        }
    }

    if (type == F_UNLCK) return 0;

    for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
        if (!g_file_locks[i].in_use) {
            g_file_locks[i] = (SiltFileLock){
                .in_use = 1,
                .ns = ns,
                .owner_kind = owner_kind,
                .owner_id = owner_id,
                .vol_id = vol_id,
                .obj_id = obj_id,
                .start = start,
                .end = end,
                .type = type,
                .pid = pid,
            };
            __atomic_fetch_add(&g_file_lock_active_count, 1U, __ATOMIC_RELEASE);
            return 0;
        }
    }
    return -ENOLCK;
}

static void file_locks_release_on_close(int desc_idx, uint8_t has_id,
                                        uint64_t vol_id, uint64_t obj_id,
                                        uint32_t remote_file_handle,
                                        int last_ref) {
    if (__builtin_expect(
            __atomic_load_n(&g_file_lock_active_count, __ATOMIC_ACQUIRE) == 0U, 1)) {
        return;
    }
    uint64_t pid = (uint64_t)sys_getpid();
    uint64_t ofd_id = (uint64_t)(desc_idx + 1);
    int released = 0;
    int still_locked = 0;
    silt_sys_lock(&g_file_lock_mtx);
    for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
        SiltFileLock* e = &g_file_locks[i];
        if (!e->in_use) continue;
        if (has_id && e->owner_kind == SILT_LOCK_OWNER_POSIX
            && e->owner_id == pid && e->vol_id == vol_id
            && e->obj_id == obj_id) {
            *e = (SiltFileLock){ 0 };
            __atomic_fetch_sub(&g_file_lock_active_count, 1U, __ATOMIC_RELEASE);
            released = 1;
            continue;
        }
        if (last_ref
            && (e->owner_kind == SILT_LOCK_OWNER_OFD
                || e->owner_kind == SILT_LOCK_OWNER_FLOCK)
            && e->owner_id == ofd_id) {
            *e = (SiltFileLock){ 0 };
            __atomic_fetch_sub(&g_file_lock_active_count, 1U, __ATOMIC_RELEASE);
            released = 1;
        }
    }
    if (released && has_id) {
        still_locked = file_lock_any_local_overlap_locked(
            vol_id, obj_id, 0, UINT64_MAX);
    }
    silt_sys_unlock(&g_file_lock_mtx);
    if (released && remote_file_handle && !still_locked) {
        (void)file_lock_remote_call(
            remote_file_handle, SILT_REMOTE_FILE_LOCK_UNLOCK, 0,
            0, UINT64_MAX, 0, NULL, NULL);
    }
    if (released) file_lock_wake_waiters();
}

static int file_lock_compute_range(SiltSysDesc* d, const struct flock* fl,
                                   uint64_t* start_out, uint64_t* end_out) {
    int64_t base = 0;
    if (fl->l_whence == SEEK_SET) {
        base = 0;
    } else if (fl->l_whence == SEEK_CUR) {
        base = (int64_t)d->offset;
    } else if (fl->l_whence == SEEK_END) {
        if (d->kind == SILT_SYS_FILE && d->handle) {
            NevaRemoteFileInfoV1 info = { 0 };
            int qrc = silt_sys_query_file(d->handle, &info);
            if (qrc < 0) return qrc;
            base = (int64_t)info.byte_size;
        } else if (d->kind == SILT_SYS_SHM) {
            base = (int64_t)d->aux_value;
        } else {
            base = 0;
        }
    } else {
        return -EINVAL;
    }

    if ((fl->l_start > 0 && base > INT64_MAX - fl->l_start)
        || (fl->l_start < 0 && base < INT64_MIN - fl->l_start)) {
        return -EOVERFLOW;
    }
    int64_t start = base + fl->l_start;
    uint64_t ustart = 0;
    uint64_t uend = UINT64_MAX;
    if (fl->l_len == 0) {
        if (start < 0) return -EINVAL;
        ustart = (uint64_t)start;
        uend = UINT64_MAX;
    } else if (fl->l_len > 0) {
        if (start < 0) return -EINVAL;
        ustart = (uint64_t)start;
        uint64_t len_m1 = (uint64_t)(fl->l_len - 1);
        uend = (ustart > UINT64_MAX - len_m1) ? UINT64_MAX : (ustart + len_m1);
    } else {
        if (start < INT64_MIN - fl->l_len) return -EOVERFLOW;
        int64_t real_start = start + fl->l_len;
        if (real_start < 0 || start <= 0) return -EINVAL;
        ustart = (uint64_t)real_start;
        uend = (uint64_t)(start - 1);
    }
    *start_out = ustart;
    *end_out = uend;
    return 0;
}

static SiltSysDesc* fd_get_locked(int fd, int* err_out);

long silt_sys_fd_flock(int fd, int op) {
    int nonblock = (op & LOCK_NB) != 0;
    int base_op = op & ~LOCK_NB;
    short lock_type;
    if (base_op == LOCK_SH) lock_type = F_RDLCK;
    else if (base_op == LOCK_EX) lock_type = F_WRLCK;
    else if (base_op == LOCK_UN) lock_type = F_UNLCK;
    else return -EINVAL;

    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = fd_get_locked(fd, NULL);
    if (!d) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -EBADF;
    }
    int desc_idx = (int)g_silt_sys_fds[fd].desc_idx - 1;
    uint64_t vol_id = 0, obj_id = 0;
    SiltSysDesc snap = *d;
    silt_sys_unlock(&g_silt_fd_lock);

    file_lock_resolve_id(desc_idx, &snap, &vol_id, &obj_id);
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* cur = fd_get_locked(fd, NULL);
    if (cur && (int)g_silt_sys_fds[fd].desc_idx - 1 == desc_idx) {
        cur->lock_vol_id = vol_id;
        cur->lock_obj_id = obj_id;
        cur->lock_id_valid = 1;
    }
    silt_sys_unlock(&g_silt_fd_lock);

    uint64_t owner_id = (uint64_t)(desc_idx + 1);
    pid_t pid = (pid_t)sys_getpid();
    uint32_t remote_handle = (snap.kind == SILT_SYS_FILE) ? snap.handle : 0U;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        uint32_t gen = __atomic_load_n(&g_file_lock_gen, __ATOMIC_ACQUIRE);
        if (lock_type == F_UNLCK) {
            silt_sys_lock(&g_file_lock_mtx);
            int rc = file_lock_apply_range_locked(
                SILT_LOCK_NS_FLOCK, SILT_LOCK_OWNER_FLOCK, owner_id,
                vol_id, obj_id, 0, UINT64_MAX, F_UNLCK, pid);
            int still_locked = file_lock_any_local_overlap_locked(
                vol_id, obj_id, 0, UINT64_MAX);
            silt_sys_unlock(&g_file_lock_mtx);
            if (rc == 0 && remote_handle && !still_locked) {
                (void)file_lock_remote_call(
                    remote_handle, SILT_REMOTE_FILE_LOCK_UNLOCK, 0,
                    0, UINT64_MAX, 0, NULL, NULL);
            }
            if (rc == 0) file_lock_wake_waiters();
            return rc;
        }

        silt_sys_lock(&g_file_lock_mtx);
        int blocked = 0;
        for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
            if (file_locks_conflict(&g_file_locks[i], SILT_LOCK_NS_FLOCK,
                                    SILT_LOCK_OWNER_FLOCK, owner_id,
                                    vol_id, obj_id, 0, UINT64_MAX,
                                    lock_type)) {
                blocked = 1;
                break;
            }
        }
        silt_sys_unlock(&g_file_lock_mtx);
        if (blocked) {
            if (nonblock) return -EWOULDBLOCK;
            if (sys_signal_epoch() != epoch) return -EINTR;
            int64_t frc = sys_futex((uintptr_t)&g_file_lock_gen,
                                    NEVA_FUTEX_WAIT | NEVA_FUTEX_PRIVATE,
                                    gen, NEVA_DEADLINE_INFINITE, 0, 0);
            if (frc == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
                return -EINTR;
            }
            continue;
        }

        int remote_acquired = 0;
        if (remote_handle) {
            uint32_t rop = (lock_type == F_WRLCK)
                ? SILT_REMOTE_FILE_LOCK_EXCLUSIVE
                : SILT_REMOTE_FILE_LOCK_SHARED;
            uint32_t rflags = nonblock ? SILT_REMOTE_FILE_LOCK_NONBLOCK : 0U;
            NevaStatus rst = file_lock_remote_call(
                remote_handle, rop, rflags, 0, UINT64_MAX, 0, NULL, NULL);
            if (rst == NEVA_STATUS_WOULD_BLOCK || rst == NEVA_STATUS_BUSY) {
                if (nonblock) return -EWOULDBLOCK;
                if (sys_signal_epoch() != epoch) return -EINTR;
                int64_t frc = sys_futex((uintptr_t)&g_file_lock_gen,
                                        NEVA_FUTEX_WAIT | NEVA_FUTEX_PRIVATE,
                                        gen, silt_sys_now_ns() + 5000000ULL,
                                        0, 0);
                if (frc == NEVA_STATUS_INTERRUPTED
                    || sys_signal_epoch() != epoch) {
                    return -EINTR;
                }
                continue;
            }
            if (rst == NEVA_STATUS_LIMIT_REACHED) return -ENOLCK;
            if (rst == NEVA_STATUS_OK) {
                remote_acquired = 1;
            } else if (rst != NEVA_STATUS_NOT_SUPPORTED
                       && rst != NEVA_STATUS_ACCESS_DENIED) {
                return -silt_sys_status_errno(rst);
            }
        }

        silt_sys_lock(&g_file_lock_mtx);
        int raced = 0;
        for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
            if (file_locks_conflict(&g_file_locks[i], SILT_LOCK_NS_FLOCK,
                                    SILT_LOCK_OWNER_FLOCK, owner_id,
                                    vol_id, obj_id, 0, UINT64_MAX,
                                    lock_type)) {
                raced = 1;
                break;
            }
        }
        int rc = 0;
        int still_locked = 1;
        if (!raced) {
            rc = file_lock_apply_range_locked(
                SILT_LOCK_NS_FLOCK, SILT_LOCK_OWNER_FLOCK, owner_id,
                vol_id, obj_id, 0, UINT64_MAX, lock_type, pid);
        } else {
            still_locked = file_lock_any_local_overlap_locked(
                vol_id, obj_id, 0, UINT64_MAX);
        }
        silt_sys_unlock(&g_file_lock_mtx);
        if (raced) {
            if (remote_acquired && !still_locked) {
                (void)file_lock_remote_call(
                    remote_handle, SILT_REMOTE_FILE_LOCK_UNLOCK, 0,
                    0, UINT64_MAX, 0, NULL, NULL);
            }
            if (nonblock) return -EWOULDBLOCK;
            continue;
        }
        if (rc == 0 && lock_type != F_WRLCK) file_lock_wake_waiters();
        return rc;
    }
}

int silt_sys_status_errno(NevaStatus status) {
    switch (status) {
        case NEVA_STATUS_OK: return 0;
        case NEVA_STATUS_INVALID_ARGUMENT: return EINVAL;
        case NEVA_STATUS_NO_MEMORY: return ENOMEM;
        case NEVA_STATUS_BAD_HANDLE: return EBADF;
        case NEVA_STATUS_ACCESS_DENIED: return EACCES;
        case NEVA_STATUS_ALREADY_EXISTS: return EEXIST;
        case NEVA_STATUS_NOT_FOUND: return ENOENT;
        case NEVA_STATUS_BUSY: return EBUSY;
        case NEVA_STATUS_WOULD_BLOCK: return EAGAIN;
        case NEVA_STATUS_INTERRUPTED: return EINTR;
        case NEVA_STATUS_TIMED_OUT: return ETIMEDOUT;
        case NEVA_STATUS_NOT_SUPPORTED: return ENOSYS;
        case NEVA_STATUS_QUOTA_EXCEEDED: return ENOSPC;
        case NEVA_STATUS_PEER_CLOSED: return EPIPE;
        case NEVA_STATUS_OVERFLOW: return EOVERFLOW;
        case NEVA_STATUS_LIMIT_REACHED: return EMFILE;
        default: return EIO;
    }
}

static int desc_alloc_locked(SiltSysKind kind, uint32_t handle, uint32_t rights,
                             int status_flags, const char* path) {
    for (int i = 0; i < SILT_SYS_DESC_MAX; i++) {
        if (g_silt_sys_descs[i].kind != SILT_SYS_FREE
            || g_silt_sys_descs[i].io_refs != 0U
            || g_silt_sys_descs[i].closing) {
            continue;
        }
        g_silt_sys_descs[i] = (SiltSysDesc){
            .kind = kind,
            .handle = handle,
            .rights = rights,
            .references = 1,
            .status_flags = status_flags,
        };
        if (path) {
            size_t len = strlen(path);
            if (len > NEVA_FS_PATH_MAX) len = NEVA_FS_PATH_MAX;
            memcpy(g_silt_sys_descs[i].path, path, len);
            g_silt_sys_descs[i].path[len] = '\0';
        }
        if (kind == SILT_SYS_SOCKET) {
            __atomic_fetch_add(&g_silt_open_tcp_sockets, 1U, __ATOMIC_RELAXED);
        }
        return i;
    }
    return -ENFILE;
}

static void fd_sync_cloexec_locked(int desc_idx) {
    SiltSysDesc* d = &g_silt_sys_descs[desc_idx];
    if ((d->kind != SILT_SYS_FILE && d->kind != SILT_SYS_DIRECTORY
         && d->kind != SILT_SYS_PIPE_READ && d->kind != SILT_SYS_PIPE_WRITE
         && d->kind != SILT_SYS_PTY_SLAVE && d->kind != SILT_SYS_PTY_MASTER
         && d->kind != SILT_SYS_SOCKETPAIR && d->kind != SILT_SYS_SHM
         && d->kind != SILT_SYS_UNIX_LISTEN && d->kind != SILT_SYS_EVENTFD
         && d->kind != SILT_SYS_DRM_PRIME)
        || (!d->handle && !d->aux_handle)) {
        return;
    }
    int all_cloexec = 1;
    int hi = g_silt_fd_hi < SILT_SYS_FD_MAX ? g_silt_fd_hi : SILT_SYS_FD_MAX;
    for (int fd = 0; fd < hi; fd++) {
        if (g_silt_sys_fds[fd].desc_idx != (uint16_t)(desc_idx + 1)) continue;
        if ((g_silt_sys_fds[fd].fd_flags & FD_CLOEXEC) == 0) {
            all_cloexec = 0;
            break;
        }
    }
    uint8_t want = all_cloexec ? 1U : 0U;
    if (d->handle_cloexec == want) return;
    uint32_t flags = all_cloexec ? HANDLE_FLAG_CLOEXEC : 0;
    if (d->handle) (void)sys_handle_set_flags(d->handle, flags);
    if ((d->kind == SILT_SYS_SOCKETPAIR || d->kind == SILT_SYS_EVENTFD)
        && d->aux_handle) {
        (void)sys_handle_set_flags(d->aux_handle, flags);
    }
    d->handle_cloexec = want;
}

static void fd_init_locked(void) {
    if (g_silt_sys_fd_ready) return;
    g_silt_sys_fd_ready = 1;
    uint32_t tty = neva_tty_handle();
    SiltSysKind kind = tty ? SILT_SYS_TTY : SILT_SYS_NULL;
    uint32_t rights = tty ? (HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC) : 0;
    int in = desc_alloc_locked(kind, tty, rights, O_RDONLY, NULL);
    int out = desc_alloc_locked(kind, tty, rights, O_WRONLY, NULL);
    int err = desc_alloc_locked(kind, tty, rights, O_WRONLY, NULL);
    if (in >= 0) {
        g_silt_sys_fds[STDIN_FILENO] = (SiltSysFd){ .desc_idx = (uint16_t)(in + 1) };
    }
    if (out >= 0) {
        g_silt_sys_fds[STDOUT_FILENO] = (SiltSysFd){ .desc_idx = (uint16_t)(out + 1) };
    }
    if (err >= 0) {
        g_silt_sys_fds[STDERR_FILENO] = (SiltSysFd){ .desc_idx = (uint16_t)(err + 1) };
    }
}

static int fd_alloc_from_locked(int desc_idx, int min_fd, int fd_flags) {
    fd_init_locked();
    if (min_fd < 0) min_fd = 0;
    for (int fd = min_fd; fd < SILT_SYS_FD_MAX; fd++) {
        if (g_silt_sys_fds[fd].desc_idx != 0) continue;
        g_silt_sys_fds[fd] = (SiltSysFd){
            .desc_idx = (uint16_t)(desc_idx + 1),
            .fd_flags = (uint8_t)fd_flags,
        };
        if (fd >= g_silt_fd_hi) g_silt_fd_hi = fd + 1;
        return fd;
    }
    return -EMFILE;
}

static int fd_capacity_locked(int required) {
    fd_init_locked();
    for (int fd = 0; fd < SILT_SYS_FD_MAX; fd++) {
        if (!g_silt_sys_fds[fd].desc_idx && --required == 0) return 0;
    }
    return -EMFILE;
}

static SiltSysDesc* fd_get_locked(int fd, int* err_out) {
    fd_init_locked();
    if (fd < 0 || fd >= SILT_SYS_FD_MAX || g_silt_sys_fds[fd].desc_idx == 0) {
        if (err_out) *err_out = -EBADF;
        return NULL;
    }
    SiltSysDesc* d = &g_silt_sys_descs[g_silt_sys_fds[fd].desc_idx - 1U];
    if (d->kind == SILT_SYS_FREE || d->closing) {
        if (err_out) *err_out = -EBADF;
        return NULL;
    }
    return d;
}

static SiltSysDesc desc_release_locked(int desc_idx, int* last_fd_ref_out) {
    SiltSysDesc closed = { 0 };
    if (last_fd_ref_out) *last_fd_ref_out = 0;
    if (desc_idx < 0 || desc_idx >= SILT_SYS_DESC_MAX) return closed;
    SiltSysDesc* d = &g_silt_sys_descs[desc_idx];
    if (d->kind == SILT_SYS_FREE || d->closing) return closed;
    if (d->references > 1U) {
        d->references--;
        fd_sync_cloexec_locked(desc_idx);
        return closed;
    }
    d->references = 0U;
    if (last_fd_ref_out) *last_fd_ref_out = 1;
    if (d->io_refs > 0U) {
        // Defer handle teardown and slot reuse until all pinned in-flight I/O
        // callers call silt_sys_fd_release().
        d->closing = 1U;
        return closed;
    }
    closed = *d;
    *d = (SiltSysDesc){ 0 };
    if (closed.kind == SILT_SYS_SOCKET) {
        __atomic_fetch_sub(&g_silt_open_tcp_sockets, 1U, __ATOMIC_RELAXED);
    }
    return closed;
}

static void desc_close_detached(SiltSysDesc* d) {
    if (!d || d->kind == SILT_SYS_FREE) return;
    if (d->wait_event) (void)sys_handle_close(d->wait_event);
    if (d->aux_wait_event) (void)sys_handle_close(d->aux_wait_event);
    if (d->kind == SILT_SYS_SOCKET) {
        silt_sys_socket_close_id((int)d->handle);
    } else if (d->kind == SILT_SYS_UNIX_LISTEN) {
        silt_sys_unix_close_listener(d);
    } else if (d->kind == SILT_SYS_UNIX_DGRAM) {
        silt_sys_unix_close_dgram(d);
    } else if (d->kind == SILT_SYS_NETLINK) {
        silt_sys_netlink_close(d);
    } else if (d->kind == SILT_SYS_TIMERFD) {
        silt_sys_timerfd_release(d->handle);
    } else if (d->kind == SILT_SYS_EPOLL) {
        silt_sys_epoll_release(d->handle);
    } else if (d->kind == SILT_SYS_SIGNALFD) {
        silt_sys_signalfd_release(d->handle);
    } else if (d->kind == SILT_SYS_PROC_FILE || d->kind == SILT_SYS_PROC_DIR) {
        silt_sys_proc_close(d);
    } else if (d->kind == SILT_SYS_DRM) {
        silt_sys_drm_close(d);
    } else if (d->kind == SILT_SYS_SND_DSP) {
        silt_sys_snd_close(d);
    } else if (d->kind == SILT_SYS_DIRECTORY) {
        if (d->aux_handle) (void)sys_shm_unmap(d->aux_handle);
        if (d->handle) (void)sys_handle_close(d->handle);
    } else if (d->kind == SILT_SYS_FILE || d->kind == SILT_SYS_PIPE_READ
               || d->kind == SILT_SYS_PIPE_WRITE || d->kind == SILT_SYS_PTY_SLAVE
               || d->kind == SILT_SYS_PTY_MASTER || d->kind == SILT_SYS_SOCKETPAIR
               || d->kind == SILT_SYS_SHM || d->kind == SILT_SYS_EVENTFD
               || d->kind == SILT_SYS_DRM_PRIME) {
        if (d->handle) (void)sys_handle_close(d->handle);
        if ((d->kind == SILT_SYS_SOCKETPAIR || d->kind == SILT_SYS_EVENTFD)
            && d->aux_handle) {
            (void)sys_handle_close(d->aux_handle);
        }
    }
}

int silt_sys_desc_alloc(SiltSysKind kind, uint32_t handle, uint32_t rights,
                        int status_flags, const char* path) {
    silt_sys_lock(&g_silt_fd_lock);
    int r = desc_alloc_locked(kind, handle, rights, status_flags, path);
    silt_sys_unlock(&g_silt_fd_lock);
    return r;
}

int silt_sys_fd_alloc_from(int desc_idx, int min_fd, int fd_flags) {
    silt_sys_lock(&g_silt_fd_lock);
    int r = fd_alloc_from_locked(desc_idx, min_fd, fd_flags);
    silt_sys_unlock(&g_silt_fd_lock);
    return r;
}

int silt_sys_fd_capacity(int required) {
    silt_sys_lock(&g_silt_fd_lock);
    int r = fd_capacity_locked(required);
    silt_sys_unlock(&g_silt_fd_lock);
    return r;
}

void silt_sys_fd_init(void) {
    silt_sys_lock(&g_silt_fd_lock);
    fd_init_locked();
    silt_sys_unlock(&g_silt_fd_lock);
}

SiltSysDesc* silt_sys_fd_get(int fd, int* err_out) {
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = fd_get_locked(fd, err_out);
    silt_sys_unlock(&g_silt_fd_lock);
    return d;
}

SiltSysDesc* silt_sys_fd_acquire(int fd, int* desc_idx_out, int* err_out) {
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = fd_get_locked(fd, err_out);
    if (!d) {
        silt_sys_unlock(&g_silt_fd_lock);
        return NULL;
    }
    int idx = (int)g_silt_sys_fds[fd].desc_idx - 1;
    d->io_refs++;
    if (desc_idx_out) *desc_idx_out = idx;
    silt_sys_unlock(&g_silt_fd_lock);
    return d;
}

void silt_sys_fd_release(int desc_idx) {
    if (desc_idx < 0 || desc_idx >= SILT_SYS_DESC_MAX) return;
    SiltSysDesc closed = { 0 };
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = &g_silt_sys_descs[desc_idx];
    if (d->io_refs > 0U) {
        d->io_refs--;
        if (d->io_refs == 0U && d->closing && d->references == 0U) {
            closed = *d;
            *d = (SiltSysDesc){ 0 };
            if (closed.kind == SILT_SYS_SOCKET) {
                __atomic_fetch_sub(&g_silt_open_tcp_sockets, 1U, __ATOMIC_RELAXED);
            }
        }
    }
    silt_sys_unlock(&g_silt_fd_lock);
    desc_close_detached(&closed);
}

int silt_sys_fd_desc_index(int fd) {
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = fd_get_locked(fd, NULL);
    int idx = d ? ((int)g_silt_sys_fds[fd].desc_idx - 1) : -1;
    silt_sys_unlock(&g_silt_fd_lock);
    return idx;
}

void silt_sys_fd_sync_cloexec(int desc_idx) {
    silt_sys_lock(&g_silt_fd_lock);
    fd_sync_cloexec_locked(desc_idx);
    silt_sys_unlock(&g_silt_fd_lock);
}

void silt_sys_desc_release(int desc_idx) {
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc closed = desc_release_locked(desc_idx, NULL);
    silt_sys_unlock(&g_silt_fd_lock);
    desc_close_detached(&closed);
}

void silt_sys_fd_after_fork_parent(void) {
    if (__builtin_expect(
            __atomic_load_n(&g_silt_open_tcp_sockets, __ATOMIC_RELAXED) == 0U, 1)) {
        return;
    }
    uint32_t sock_ids[SILT_SYS_DESC_MAX];
    int count = 0;
    silt_sys_lock(&g_silt_fd_lock);
    for (int i = 0; i < SILT_SYS_DESC_MAX; i++) {
        if (g_silt_sys_descs[i].kind == SILT_SYS_SOCKET
            && !g_silt_sys_descs[i].closing) {
            sock_ids[count++] = g_silt_sys_descs[i].handle;
        }
    }
    silt_sys_unlock(&g_silt_fd_lock);
    for (int i = 0; i < count; i++) {
        silt_sys_socket_addref((int)sock_ids[i]);
    }
}

void silt_sys_fd_after_fork_child(void) {
    silt_sys_drm_after_fork_child();
    silt_sys_snd_after_fork_child();
    silt_sys_syslog_reset_locks_in_child();
    silt_sys_net_after_fork_child();
    silt_sys_time_after_fork_child();
    silt_sys_lock_reset(&g_file_lock_mtx);
    silt_sys_lock_reset(&g_self_exe_lock);
    silt_sys_lock_reset(&g_dir_enum_lock);
    // Sibling threads do not survive fork(); clear inherited io_refs and
    // finalize any descriptors whose final close was deferred.
    for (int i = 0; i < SILT_SYS_DESC_MAX; i++) {
        SiltSysDesc* d = &g_silt_sys_descs[i];
        if (d->kind == SILT_SYS_FREE) continue;
        d->io_refs = 0U;
        if (d->closing && d->references == 0U) {
            SiltSysDesc closed = *d;
            *d = (SiltSysDesc){ 0 };
            if (closed.kind == SILT_SYS_SOCKET) {
                __atomic_fetch_sub(&g_silt_open_tcp_sockets, 1U, __ATOMIC_RELAXED);
            }
            desc_close_detached(&closed);
        }
    }
    // POSIX fcntl record locks are not inherited across fork(); clear them.
    if (__atomic_load_n(&g_file_lock_active_count, __ATOMIC_RELAXED) != 0U) {
        for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
            if (g_file_locks[i].in_use
                && g_file_locks[i].owner_kind == SILT_LOCK_OWNER_POSIX) {
                g_file_locks[i] = (SiltFileLock){ 0 };
                __atomic_fetch_sub(&g_file_lock_active_count, 1U, __ATOMIC_RELAXED);
            }
        }
    }
    silt_sys_lock_reset(&g_file_io_shm_lock);
    for (uint32_t i = 0; i < SILT_FILE_IO_POOL_SLOTS; i++) {
        if (g_file_io_shm_pool[i].handle) {
            (void)sys_handle_close(g_file_io_shm_pool[i].handle);
        }
        g_file_io_shm_pool[i] = (SiltFileIoShmSlot){ 0 };
        if (g_file_io_small_shm_pool[i].handle) {
            (void)sys_handle_close(g_file_io_small_shm_pool[i].handle);
        }
        g_file_io_small_shm_pool[i] = (SiltFileIoShmSlot){ 0 };
    }
}

void silt_sys_fd_exit(void) {
    for (;;) {
        SiltSysDesc closed = { 0 };
        silt_sys_lock(&g_silt_fd_lock);
        int hi = g_silt_fd_hi < SILT_SYS_FD_MAX ? g_silt_fd_hi : SILT_SYS_FD_MAX;
        if (g_silt_sys_fd_ready) {
            for (int fd = 0; fd < hi; fd++) {
                if (g_silt_sys_fds[fd].desc_idx) {
                    int idx = (int)g_silt_sys_fds[fd].desc_idx - 1;
                    g_silt_sys_fds[fd] = (SiltSysFd){ 0 };
                    closed = desc_release_locked(idx, NULL);
                    break;
                }
            }
        }
        int done = 1;
        if (g_silt_sys_fd_ready) {
            for (int fd = 0; fd < hi; fd++) {
                if (g_silt_sys_fds[fd].desc_idx) {
                    done = 0;
                    break;
                }
            }
        }
        silt_sys_unlock(&g_silt_fd_lock);
        if (closed.kind != SILT_SYS_FREE) {
            if (closed.kind == SILT_SYS_FILE && closed.handle
                && closed.lock_id_valid) {
                (void)file_lock_remote_call(
                    closed.handle, SILT_REMOTE_FILE_LOCK_UNLOCK, 0,
                    0, UINT64_MAX, 0, NULL, NULL);
            }
            desc_close_detached(&closed);
        }
        if (done) break;
    }
    uint32_t to_unmap[SILT_FILE_IO_POOL_SLOTS * 2U];
    size_t n_unmap = 0;
    silt_sys_lock(&g_file_io_shm_lock);
    for (uint32_t i = 0; i < SILT_FILE_IO_POOL_SLOTS; i++) {
        if (g_file_io_shm_pool[i].handle) {
            to_unmap[n_unmap++] = g_file_io_shm_pool[i].handle;
        }
        g_file_io_shm_pool[i] = (SiltFileIoShmSlot){ 0 };
        if (g_file_io_small_shm_pool[i].handle) {
            to_unmap[n_unmap++] = g_file_io_small_shm_pool[i].handle;
        }
        g_file_io_small_shm_pool[i] = (SiltFileIoShmSlot){ 0 };
    }
    silt_sys_unlock(&g_file_io_shm_lock);
    for (size_t i = 0; i < n_unmap; i++) {
        (void)sys_shm_unmap(to_unmap[i]);
    }
}

long silt_sys_close(int fd) {
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = fd_get_locked(fd, NULL);
    if (!d) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -EBADF;
    }
    int idx = (int)g_silt_sys_fds[fd].desc_idx - 1;
    uint8_t has_lock_id = d->lock_id_valid;
    uint64_t lock_vol = d->lock_vol_id;
    uint64_t lock_obj = d->lock_obj_id;
    uint32_t lock_handle = (d->kind == SILT_SYS_FILE) ? d->handle : 0U;
    g_silt_sys_fds[fd] = (SiltSysFd){ 0 };
    int last_ref = 0;
    int pinned_for_unlock = 0;
    SiltSysDesc closed = desc_release_locked(idx, &last_ref);
    if (closed.kind == SILT_SYS_FREE && has_lock_id && lock_handle) {
        g_silt_sys_descs[idx].io_refs++;
        pinned_for_unlock = 1;
    }
    silt_sys_unlock(&g_silt_fd_lock);
    file_locks_release_on_close(
        idx, has_lock_id, lock_vol, lock_obj, lock_handle, last_ref);
    if (pinned_for_unlock) silt_sys_fd_release(idx);
    silt_sys_epoll_notify_fd_closed(fd, idx);
    desc_close_detached(&closed);
    return 0;
}

long silt_sys_dup(int oldfd) {
    silt_sys_lock(&g_silt_fd_lock);
    if (!fd_get_locked(oldfd, NULL)) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -EBADF;
    }
    int desc = (int)g_silt_sys_fds[oldfd].desc_idx - 1;
    int fd = fd_alloc_from_locked(desc, 0, 0);
    if (fd >= 0) {
        g_silt_sys_descs[desc].references++;
        fd_sync_cloexec_locked(desc);
    }
    silt_sys_unlock(&g_silt_fd_lock);
    return fd;
}

long silt_sys_dup3(int oldfd, int newfd, int flags) {
    if ((flags & ~O_CLOEXEC) != 0) return -EINVAL;
    if (oldfd == newfd) return -EINVAL;
    if (newfd < 0 || newfd >= SILT_SYS_FD_MAX) return -EBADF;
    silt_sys_lock(&g_silt_fd_lock);
    if (!fd_get_locked(oldfd, NULL)) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -EBADF;
    }
    SiltSysDesc closed = { 0 };
    int old_new_idx = -1;
    uint8_t old_has_lock_id = 0;
    uint64_t old_lock_vol = 0, old_lock_obj = 0;
    uint32_t old_lock_handle = 0;
    int old_last_ref = 0;
    int old_pinned_for_unlock = 0;
    if (g_silt_sys_fds[newfd].desc_idx) {
        old_new_idx = (int)g_silt_sys_fds[newfd].desc_idx - 1;
        old_has_lock_id = g_silt_sys_descs[old_new_idx].lock_id_valid;
        old_lock_vol = g_silt_sys_descs[old_new_idx].lock_vol_id;
        old_lock_obj = g_silt_sys_descs[old_new_idx].lock_obj_id;
        old_lock_handle = (g_silt_sys_descs[old_new_idx].kind == SILT_SYS_FILE)
            ? g_silt_sys_descs[old_new_idx].handle : 0U;
        g_silt_sys_fds[newfd] = (SiltSysFd){ 0 };
        closed = desc_release_locked(old_new_idx, &old_last_ref);
        if (closed.kind == SILT_SYS_FREE && old_has_lock_id && old_lock_handle) {
            g_silt_sys_descs[old_new_idx].io_refs++;
            old_pinned_for_unlock = 1;
        }
    }
    int desc = (int)g_silt_sys_fds[oldfd].desc_idx - 1;
    g_silt_sys_fds[newfd] = (SiltSysFd){
        .desc_idx = (uint16_t)(desc + 1),
        .fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0,
    };
    if (newfd >= g_silt_fd_hi) g_silt_fd_hi = newfd + 1;
    g_silt_sys_descs[desc].references++;
    fd_sync_cloexec_locked(desc);
    silt_sys_unlock(&g_silt_fd_lock);
    if (old_new_idx >= 0) {
        file_locks_release_on_close(
            old_new_idx, old_has_lock_id, old_lock_vol, old_lock_obj,
            old_lock_handle, old_last_ref);
        if (old_pinned_for_unlock) silt_sys_fd_release(old_new_idx);
        silt_sys_epoll_notify_fd_closed(newfd, old_new_idx);
    }
    desc_close_detached(&closed);
    return newfd;
}

long silt_sys_fcntl(int fd, int cmd, long arg) {
    silt_sys_lock(&g_silt_fd_lock);
    SiltSysDesc* d = fd_get_locked(fd, NULL);
    if (!d) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -EBADF;
    }
    int desc = (int)g_silt_sys_fds[fd].desc_idx - 1;

    switch (cmd) {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            int min_fd = (int)arg;
            if (min_fd < 0 || min_fd >= SILT_SYS_FD_MAX) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EINVAL;
            }
            int out = fd_alloc_from_locked(
                desc, min_fd, cmd == F_DUPFD_CLOEXEC ? FD_CLOEXEC : 0);
            if (out >= 0) {
                g_silt_sys_descs[desc].references++;
                fd_sync_cloexec_locked(desc);
            }
            silt_sys_unlock(&g_silt_fd_lock);
            return out;
        }
        case F_GETFD: {
            long r = (long)g_silt_sys_fds[fd].fd_flags;
            silt_sys_unlock(&g_silt_fd_lock);
            return r;
        }
        case F_SETFD:
            g_silt_sys_fds[fd].fd_flags = (arg & FD_CLOEXEC) ? FD_CLOEXEC : 0;
            fd_sync_cloexec_locked(desc);
            silt_sys_unlock(&g_silt_fd_lock);
            return 0;
        case F_GETFL: {
            int sf = d->status_flags;
            SiltSysKind kind = d->kind;
            uint32_t handle = d->handle;
            silt_sys_unlock(&g_silt_fd_lock);
            if (kind == SILT_SYS_PTY_MASTER || kind == SILT_SYS_PTY_SLAVE) {
                int64_t rflags = (int64_t)sys_rpc(
                    handle, REMOTE_OBJECT_RPC_GET_OPEN_FLAGS, 0, 0);
                if (rflags < 0) return -EIO;
                sf = (sf & ~O_NONBLOCK)
                    | ((rflags & NEVA_REMOTE_OPEN_NONBLOCK) ? O_NONBLOCK : 0);
            }
            return (long)sf;
        }
        case F_SETFL: {
            SiltSysKind kind = d->kind;
            uint32_t handle = d->handle;
            silt_sys_unlock(&g_silt_fd_lock);
            if (kind == SILT_SYS_PTY_MASTER || kind == SILT_SYS_PTY_SLAVE) {
                int64_t st = (int64_t)sys_rpc(
                    handle, REMOTE_OBJECT_RPC_SET_OPEN_FLAGS,
                    (arg & O_NONBLOCK) ? NEVA_REMOTE_OPEN_NONBLOCK : 0, 0);
                if (st < 0) return -EIO;
            }
            silt_sys_lock(&g_silt_fd_lock);
            d = fd_get_locked(fd, NULL);
            if (!d) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EBADF;
            }
            int mutable_mask = O_APPEND | O_NONBLOCK;
            d->status_flags = (d->status_flags & ~mutable_mask)
                | ((int)arg & mutable_mask);
            silt_sys_unlock(&g_silt_fd_lock);
            return 0;
        }
        case F_GETLK:
        case 36: /* F_OFD_GETLK */ {
            struct flock* fl = (struct flock*)(uintptr_t)arg;
            SiltSysDesc snap = *d;
            silt_sys_unlock(&g_silt_fd_lock);
            if (!fl) return -EFAULT;
            if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK) {
                return -EINVAL;
            }
            if (cmd == 36 && fl->l_pid != 0) return -EINVAL;
            uint64_t start = 0, end = 0;
            int rrc = file_lock_compute_range(&snap, fl, &start, &end);
            if (rrc < 0) return rrc;
            uint64_t vol_id = 0, obj_id = 0;
            file_lock_resolve_id(desc, &snap, &vol_id, &obj_id);
            silt_sys_lock(&g_silt_fd_lock);
            SiltSysDesc* cur = fd_get_locked(fd, NULL);
            if (cur && (int)g_silt_sys_fds[fd].desc_idx - 1 == desc) {
                cur->lock_vol_id = vol_id;
                cur->lock_obj_id = obj_id;
                cur->lock_id_valid = 1;
            }
            silt_sys_unlock(&g_silt_fd_lock);

            SiltLockOwnerKind okind = (cmd == 36)
                ? SILT_LOCK_OWNER_OFD : SILT_LOCK_OWNER_POSIX;
            uint64_t oid = (cmd == 36)
                ? (uint64_t)(desc + 1) : (uint64_t)sys_getpid();
            silt_sys_lock(&g_file_lock_mtx);
            int found = 0;
            for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
                const SiltFileLock* e = &g_file_locks[i];
                if (file_locks_conflict(e, SILT_LOCK_NS_POSIX, okind, oid,
                                        vol_id, obj_id, start, end,
                                        fl->l_type)) {
                    fl->l_type = e->type;
                    fl->l_whence = SEEK_SET;
                    fl->l_start = (off_t)e->start;
                    fl->l_len = (e->end == UINT64_MAX)
                        ? 0 : (off_t)(e->end - e->start + 1ULL);
                    fl->l_pid = (e->owner_kind == SILT_LOCK_OWNER_OFD)
                        ? (pid_t)-1 : e->pid;
                    found = 1;
                    break;
                }
            }
            silt_sys_unlock(&g_file_lock_mtx);
            if (!found && snap.kind == SILT_SYS_FILE && snap.handle) {
                uint32_t holder_pid = 0;
                uint32_t holder_op = 0;
                uint32_t want_op = (fl->l_type == F_WRLCK)
                    ? SILT_REMOTE_FILE_LOCK_EXCLUSIVE
                    : SILT_REMOTE_FILE_LOCK_SHARED;
                NevaStatus rst = file_lock_remote_call(
                    snap.handle, SILT_REMOTE_FILE_LOCK_GETLK, 0,
                    start, end, want_op, &holder_pid, &holder_op);
                if (rst == NEVA_STATUS_OK && holder_pid != 0
                    && (holder_op == SILT_REMOTE_FILE_LOCK_SHARED
                        || holder_op == SILT_REMOTE_FILE_LOCK_EXCLUSIVE)) {
                    fl->l_type = (holder_op == SILT_REMOTE_FILE_LOCK_EXCLUSIVE)
                        ? F_WRLCK : F_RDLCK;
                    fl->l_whence = SEEK_SET;
                    fl->l_start = (off_t)start;
                    fl->l_len = (end == UINT64_MAX)
                        ? 0 : (off_t)(end - start + 1ULL);
                    fl->l_pid = (pid_t)holder_pid;
                    found = 1;
                }
            }
            if (!found) fl->l_type = F_UNLCK;
            return 0;
        }
        case F_SETLK:
        case F_SETLKW:
        case 37: /* F_OFD_SETLK */
        case 38: /* F_OFD_SETLKW */ {
            const struct flock* fl = (const struct flock*)(uintptr_t)arg;
            SiltSysDesc snap = *d;
            silt_sys_unlock(&g_silt_fd_lock);
            if (!fl) return -EFAULT;
            if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK
                && fl->l_type != F_UNLCK) {
                return -EINVAL;
            }
            int is_ofd = (cmd == 37 || cmd == 38);
            int blocking = (cmd == F_SETLKW || cmd == 38);
            if (is_ofd && fl->l_pid != 0) return -EINVAL;
            int acc = snap.status_flags & O_ACCMODE;
            if (fl->l_type == F_RDLCK && acc == O_WRONLY) return -EBADF;
            if (fl->l_type == F_WRLCK && acc == O_RDONLY) return -EBADF;

            uint64_t start = 0, end = 0;
            int rrc = file_lock_compute_range(&snap, fl, &start, &end);
            if (rrc < 0) return rrc;
            uint64_t vol_id = 0, obj_id = 0;
            file_lock_resolve_id(desc, &snap, &vol_id, &obj_id);
            silt_sys_lock(&g_silt_fd_lock);
            SiltSysDesc* cur = fd_get_locked(fd, NULL);
            if (cur && (int)g_silt_sys_fds[fd].desc_idx - 1 == desc) {
                cur->lock_vol_id = vol_id;
                cur->lock_obj_id = obj_id;
                cur->lock_id_valid = 1;
            }
            silt_sys_unlock(&g_silt_fd_lock);

            SiltLockOwnerKind okind = is_ofd
                ? SILT_LOCK_OWNER_OFD : SILT_LOCK_OWNER_POSIX;
            pid_t pid = (pid_t)sys_getpid();
            uint64_t oid = is_ofd ? (uint64_t)(desc + 1) : (uint64_t)pid;
            uint32_t remote_handle = (snap.kind == SILT_SYS_FILE)
                ? snap.handle : 0U;
            uint64_t epoch = sys_signal_epoch();
            for (;;) {
                uint32_t gen = __atomic_load_n(&g_file_lock_gen, __ATOMIC_ACQUIRE);
                if (fl->l_type == F_UNLCK) {
                    silt_sys_lock(&g_file_lock_mtx);
                    int rc = file_lock_apply_range_locked(
                        SILT_LOCK_NS_POSIX, okind, oid,
                        vol_id, obj_id, start, end, F_UNLCK, pid);
                    int still_locked = file_lock_any_local_overlap_locked(
                        vol_id, obj_id, start, end);
                    silt_sys_unlock(&g_file_lock_mtx);
                    if (rc == 0 && remote_handle && !still_locked) {
                        (void)file_lock_remote_call(
                            remote_handle, SILT_REMOTE_FILE_LOCK_UNLOCK, 0,
                            start, end, 0, NULL, NULL);
                    }
                    if (rc == 0) file_lock_wake_waiters();
                    return rc;
                }

                silt_sys_lock(&g_file_lock_mtx);
                int blocked = 0;
                for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
                    if (file_locks_conflict(&g_file_locks[i],
                                            SILT_LOCK_NS_POSIX, okind, oid,
                                            vol_id, obj_id, start, end,
                                            fl->l_type)) {
                        blocked = 1;
                        break;
                    }
                }
                silt_sys_unlock(&g_file_lock_mtx);
                if (blocked) {
                    if (!blocking) return -EAGAIN;
                    if (sys_signal_epoch() != epoch) return -EINTR;
                    int64_t frc = sys_futex((uintptr_t)&g_file_lock_gen,
                                            NEVA_FUTEX_WAIT | NEVA_FUTEX_PRIVATE,
                                            gen, NEVA_DEADLINE_INFINITE, 0, 0);
                    if (frc == NEVA_STATUS_INTERRUPTED
                        || sys_signal_epoch() != epoch) {
                        return -EINTR;
                    }
                    continue;
                }

                int remote_acquired = 0;
                if (remote_handle) {
                    uint32_t rop = (fl->l_type == F_WRLCK)
                        ? SILT_REMOTE_FILE_LOCK_EXCLUSIVE
                        : SILT_REMOTE_FILE_LOCK_SHARED;
                    uint32_t rflags = blocking
                        ? 0U : SILT_REMOTE_FILE_LOCK_NONBLOCK;
                    NevaStatus rst = file_lock_remote_call(
                        remote_handle, rop, rflags, start, end, 0, NULL, NULL);
                    if (rst == NEVA_STATUS_WOULD_BLOCK
                        || rst == NEVA_STATUS_BUSY) {
                        if (!blocking) return -EAGAIN;
                        if (sys_signal_epoch() != epoch) return -EINTR;
                        int64_t frc = sys_futex(
                            (uintptr_t)&g_file_lock_gen,
                            NEVA_FUTEX_WAIT | NEVA_FUTEX_PRIVATE,
                            gen, silt_sys_now_ns() + 5000000ULL, 0, 0);
                        if (frc == NEVA_STATUS_INTERRUPTED
                            || sys_signal_epoch() != epoch) {
                            return -EINTR;
                        }
                        continue;
                    }
                    if (rst == NEVA_STATUS_LIMIT_REACHED) return -ENOLCK;
                    if (rst == NEVA_STATUS_OK) {
                        remote_acquired = 1;
                    } else if (rst != NEVA_STATUS_NOT_SUPPORTED
                               && rst != NEVA_STATUS_ACCESS_DENIED) {
                        return -silt_sys_status_errno(rst);
                    }
                }

                silt_sys_lock(&g_file_lock_mtx);
                int raced = 0;
                for (uint32_t i = 0; i < SILT_FILE_LOCK_MAX; i++) {
                    if (file_locks_conflict(&g_file_locks[i],
                                            SILT_LOCK_NS_POSIX, okind, oid,
                                            vol_id, obj_id, start, end,
                                            fl->l_type)) {
                        raced = 1;
                        break;
                    }
                }
                int rc = 0;
                int still_locked = 1;
                if (!raced) {
                    rc = file_lock_apply_range_locked(
                        SILT_LOCK_NS_POSIX, okind, oid,
                        vol_id, obj_id, start, end, fl->l_type, pid);
                } else {
                    still_locked = file_lock_any_local_overlap_locked(
                        vol_id, obj_id, start, end);
                }
                silt_sys_unlock(&g_file_lock_mtx);
                if (raced) {
                    if (remote_acquired && !still_locked) {
                        (void)file_lock_remote_call(
                            remote_handle, SILT_REMOTE_FILE_LOCK_UNLOCK, 0,
                            start, end, 0, NULL, NULL);
                    }
                    if (!blocking) return -EAGAIN;
                    continue;
                }
                if (rc == 0 && fl->l_type != F_WRLCK) {
                    file_lock_wake_waiters();
                }
                return rc;
            }
        }
        case 1033: /* F_ADD_SEALS */ {
            if (d->kind != SILT_SYS_SHM || !d->handle) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EINVAL;
            }
            if ((d->status_flags & O_ACCMODE) == O_RDONLY) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EPERM;
            }
            unsigned long req_seals = (unsigned long)arg;
            if ((req_seals & ~0x0FUL) != 0UL) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EINVAL;
            }
            uint32_t neva_seals = 0;
            if (req_seals & 0x01UL) neva_seals |= VM_OBJECT_SEAL_SEAL;
            if (req_seals & 0x02UL) neva_seals |= VM_OBJECT_SEAL_SHRINK;
            if (req_seals & 0x04UL) neva_seals |= VM_OBJECT_SEAL_GROW;
            if (req_seals & 0x08UL) neva_seals |= VM_OBJECT_SEAL_WRITE;
            uint32_t vmo_h = d->handle;
            silt_sys_unlock(&g_silt_fd_lock);

            int64_t rc = (int64_t)sys_rpc(vmo_h, VM_OBJECT_RPC_SEAL,
                                          (uint64_t)neva_seals, 0);
            if (rc < 0) {
                if (rc == NEVA_STATUS_ACCESS_DENIED) return -EPERM;
                if (rc == NEVA_STATUS_BUSY) return -EBUSY;
                if (rc == NEVA_STATUS_NOT_SUPPORTED) return -ENOTSUP;
                if (rc == NEVA_STATUS_INVALID_ARGUMENT) return -EINVAL;
                return -EIO;
            }
            uint16_t linux_seals = 0;
            if ((uint64_t)rc & VM_OBJECT_SEAL_SEAL)   linux_seals |= 0x01U;
            if ((uint64_t)rc & VM_OBJECT_SEAL_SHRINK) linux_seals |= 0x02U;
            if ((uint64_t)rc & VM_OBJECT_SEAL_GROW)   linux_seals |= 0x04U;
            if ((uint64_t)rc & VM_OBJECT_SEAL_WRITE)  linux_seals |= 0x08U;
            silt_sys_lock(&g_silt_fd_lock);
            SiltSysDesc* cur = fd_get_locked(fd, NULL);
            if (cur && cur->kind == SILT_SYS_SHM && cur->handle == vmo_h) {
                cur->shm_seals = linux_seals;
            }
            silt_sys_unlock(&g_silt_fd_lock);
            return 0;
        }
        case 1034: /* F_GET_SEALS */ {
            if (d->kind != SILT_SYS_SHM || !d->handle) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EINVAL;
            }
            uint32_t vmo_h = d->handle;
            silt_sys_unlock(&g_silt_fd_lock);

            NevaVmObjectInfoV1 info = { 0 };
            int64_t rc = (int64_t)sys_rpc(vmo_h, VM_OBJECT_RPC_QUERY,
                                          (uint64_t)(uintptr_t)&info,
                                          sizeof(info));
            if (rc != NEVA_STATUS_OK
                || info.magic != NEVA_VM_OBJECT_INFO_MAGIC
                || info.size != sizeof(info)) {
                return -EIO;
            }
            long linux_seals = 0;
            if (info.flags & VM_OBJECT_FLAG_SEAL_SEAL)   linux_seals |= 0x01L;
            if (info.flags & VM_OBJECT_FLAG_SEAL_SHRINK) linux_seals |= 0x02L;
            if (info.flags & VM_OBJECT_FLAG_SEAL_GROW)   linux_seals |= 0x04L;
            if (info.flags & VM_OBJECT_FLAG_SEAL_WRITE)  linux_seals |= 0x08L;
            return linux_seals;
        }
        case 1035: /* F_GET_RW_HINT */
        case 1036: /* F_SET_RW_HINT */
            silt_sys_unlock(&g_silt_fd_lock);
            return 0;
        default:
            silt_sys_unlock(&g_silt_fd_lock);
            return -EINVAL;
    }
}

long silt_sys_pipe2(int pipefd[2], int flags) {
    if (!pipefd) return -EFAULT;
    if ((flags & ~(O_CLOEXEC | O_NONBLOCK)) != 0) return -EINVAL;
    if (silt_sys_fd_capacity(2) < 0) return -EMFILE;

    uint32_t reader = 0;
    uint32_t writer = 0;
    if (sys_byte_stream_create(&reader, &writer) != NEVA_STATUS_OK
        || !reader || !writer) {
        return -ENFILE;
    }
    int status_flags = (flags & O_NONBLOCK) ? O_NONBLOCK : 0;
    int fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;

    silt_sys_lock(&g_silt_fd_lock);
    int r_desc = desc_alloc_locked(
        SILT_SYS_PIPE_READ, reader,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER,
        O_RDONLY | status_flags, NULL);
    int w_desc = r_desc >= 0 ? desc_alloc_locked(
        SILT_SYS_PIPE_WRITE, writer,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER,
        O_WRONLY | status_flags, NULL) : -ENFILE;
    int rfd = (r_desc >= 0 && w_desc >= 0) ? fd_alloc_from_locked(r_desc, 0, fd_flags) : -EMFILE;
    int wfd = (rfd >= 0) ? fd_alloc_from_locked(w_desc, 0, fd_flags) : -EMFILE;
    if (r_desc < 0 || w_desc < 0 || rfd < 0 || wfd < 0) {
        if (rfd >= 0) g_silt_sys_fds[rfd] = (SiltSysFd){ 0 };
        if (wfd >= 0) g_silt_sys_fds[wfd] = (SiltSysFd){ 0 };
        if (r_desc >= 0) g_silt_sys_descs[r_desc] = (SiltSysDesc){ 0 };
        if (w_desc >= 0) g_silt_sys_descs[w_desc] = (SiltSysDesc){ 0 };
        silt_sys_unlock(&g_silt_fd_lock);
        (void)sys_handle_close(reader);
        (void)sys_handle_close(writer);
        return (r_desc < 0) ? r_desc : (w_desc < 0 ? w_desc : -EMFILE);
    }
    fd_sync_cloexec_locked(r_desc);
    fd_sync_cloexec_locked(w_desc);
    silt_sys_unlock(&g_silt_fd_lock);
    pipefd[0] = rfd;
    pipefd[1] = wfd;
    return 0;
}

long silt_sys_lseek(int fd, off_t offset, int whence) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    long ret = 0;
    if ((d->kind == SILT_SYS_DIRECTORY || d->kind == SILT_SYS_PROC_DIR
         || d->kind == SILT_SYS_ROOT_DIR || d->kind == SILT_SYS_DRM_DIR
         || d->kind == SILT_SYS_SYSFS_DIR)
        && offset == 0 && whence == SEEK_SET) {
        uint32_t old_aux = 0;
        // Serialize directory SHM teardown against concurrent getdents64().
        silt_sys_lock(&g_dir_enum_lock);
        silt_sys_lock(&g_silt_fd_lock);
        if (d->kind == SILT_SYS_DIRECTORY && d->aux_handle) {
            old_aux = d->aux_handle;
            d->aux_handle = 0;
        }
        d->aux_value = 0;
        d->offset = 0;
        d->dir_cookie = 0;
        d->dir_eof = 0;
        silt_sys_unlock(&g_silt_fd_lock);
        if (old_aux) (void)sys_shm_unmap(old_aux);
        silt_sys_unlock(&g_dir_enum_lock);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (d->kind == SILT_SYS_NULL || d->kind == SILT_SYS_ZERO
        || d->kind == SILT_SYS_URANDOM) {
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (d->kind != SILT_SYS_FILE && d->kind != SILT_SYS_SHM
        && d->kind != SILT_SYS_PROC_STATM
        && d->kind != SILT_SYS_PROC_FILE
        && d->kind != SILT_SYS_SYSFS_FILE
        && d->kind != SILT_SYS_SND_STAT) {
        silt_sys_fd_release(desc_idx);
        return -ESPIPE;
    }
    uint64_t size = 0;
    if (whence == SEEK_END) {
        if (d->kind == SILT_SYS_PROC_FILE) {
            size = (uint64_t)d->proc_len;
        } else if (d->kind == SILT_SYS_SYSFS_FILE) {
            size = (uint64_t)silt_sys_drm_uevent_size();
        } else if (d->kind == SILT_SYS_SND_STAT) {
            size = (uint64_t)silt_sys_snd_stat_size();
        } else if (d->kind == SILT_SYS_SHM) {
            silt_sys_lock(&g_silt_fd_lock);
            size = d->aux_value;
            silt_sys_unlock(&g_silt_fd_lock);
        } else if (d->kind == SILT_SYS_FILE) {
            silt_sys_lock(&g_silt_fd_lock);
            int cached = d->meta_cached;
            uint64_t csize = d->cached_size;
            uint32_t handle = d->handle;
            int acc = d->status_flags & O_ACCMODE;
            silt_sys_unlock(&g_silt_fd_lock);
            if (cached) {
                size = csize;
            } else {
                NevaRemoteFileInfoV1 info = { 0 };
                int rc = silt_sys_query_file(handle, &info);
                if (rc < 0) {
                    silt_sys_fd_release(desc_idx);
                    return rc;
                }
                size = info.byte_size;
                if (acc == O_RDONLY) {
                    silt_sys_lock(&g_silt_fd_lock);
                    d->cached_size = info.byte_size;
                    d->cached_change_gen = info.change_generation;
                    d->meta_cached = 1;
                    silt_sys_unlock(&g_silt_fd_lock);
                }
            }
        }
    }
    silt_sys_lock(&g_silt_fd_lock);
    int64_t base = 0;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = (int64_t)d->offset;
    else if (whence == SEEK_END) base = (int64_t)size;
    else {
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return -EINVAL;
    }

    if (offset < -base) {
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return -EINVAL;
    }
    uint64_t target = (uint64_t)(base + offset);
    d->offset = target;
    ret = (long)target;
    silt_sys_unlock(&g_silt_fd_lock);
    silt_sys_fd_release(desc_idx);
    return ret;
}

long silt_sys_stream_io_timeout(uint32_t handle, int status_flags, void* buf,
                                size_t count, int writing, uint64_t timeout_ns) {
    if (!handle) {
        if (writing) {
            if (writing == 1) (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
            return -EPIPE;
        }
        return 0;
    }
    if (!buf && count > 0) return -EFAULT;
    if (count == 0) return 0;

    int nonblock = (status_flags & O_NONBLOCK) != 0;
    uint64_t deadline = NEVA_DEADLINE_INFINITE;
    if (timeout_ns > 0ULL) {
        uint64_t now = silt_sys_now_ns();
        deadline = (timeout_ns >= UINT64_MAX - now)
            ? NEVA_DEADLINE_INFINITE : (now + timeout_ns);
    }
    size_t done = 0;
    uint64_t epoch = sys_signal_epoch();
    while (done < count) {
        size_t chunk = count - done;
        if (chunk > NEVA_BYTE_STREAM_IO_MAX) chunk = NEVA_BYTE_STREAM_IO_MAX;
        uint32_t method = writing ? BYTE_STREAM_RPC_WRITE : BYTE_STREAM_RPC_READ;
        uint64_t addr = (uint64_t)(uintptr_t)((const uint8_t*)buf + done);
        int64_t res = (int64_t)sys_rpc(handle, method, addr, chunk);
        if (res == NEVA_STATUS_WOULD_BLOCK) {
            if (nonblock || (!writing && done > 0)) {
                return done > 0 ? (long)done : -EAGAIN;
            }
            if (deadline != NEVA_DEADLINE_INFINITE
                && silt_sys_now_ns() >= deadline) {
                return done > 0 ? (long)done : -EAGAIN;
            }
            SiltCleanup cleanup;
            uint32_t mask = silt_cleanup_begin(&cleanup);
            int64_t ev = (int64_t)sys_rpc(
                handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
            if (ev > 0 && ev <= UINT32_MAX) {
                ev = (int64_t)silt_cleanup_adopt(&cleanup, (uint32_t)ev);
            }
            silt_cleanup_ready(mask);
            if (ev <= 0 || ev > UINT32_MAX) {
                silt_cleanup_end(&cleanup);
                return done > 0 ? (long)done : -EIO;
            }
            res = (int64_t)sys_rpc(handle, method, addr, chunk);
            if (res == NEVA_STATUS_WOULD_BLOCK) {
                NevaStatus st = sys_event_wait_epoch(
                    (uint32_t)ev, deadline, epoch);
                silt_cleanup_end(&cleanup);
                if (st == NEVA_STATUS_OK) continue;
                if (st == NEVA_STATUS_TIMED_OUT) {
                    return done > 0 ? (long)done : -EAGAIN;
                }
                return done > 0 ? (long)done
                    : ((st == NEVA_STATUS_INTERRUPTED || st == NEVA_STATUS_CANCELLED)
                        ? -EINTR : -silt_sys_status_errno(st));
            }
            silt_cleanup_end(&cleanup);
        }
        if (res < 0) {
            if (res == NEVA_STATUS_PEER_CLOSED) {
                if (!writing) return (long)done;
                if (done == 0 && writing == 1) {
                    (void)silt_sys_kill((pid_t)sys_getpid(), SIGPIPE);
                }
                return done > 0 ? (long)done : -EPIPE;
            }
            return done > 0 ? (long)done : -silt_sys_status_errno((NevaStatus)res);
        }
        if (res == 0) break;
        done += (size_t)res;
        if (!writing && (size_t)res < chunk) break;
    }
    return (long)done;
}

long silt_sys_stream_io(uint32_t handle, int status_flags, void* buf,
                        size_t count, int writing) {
    return silt_sys_stream_io_timeout(
        handle, status_flags, buf, count, writing, 0ULL);
}

static size_t statm_append_u64(char* dst, uint64_t v) {
    char rev[24];
    size_t r = 0;
    do {
        rev[r++] = (char)('0' + v % 10U);
        v /= 10U;
    } while (v != 0);
    for (size_t i = 0; i < r; i++) dst[i] = rev[r - i - 1U];
    return r;
}

static long proc_statm_io(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov) {
    if (!buf && count > 0) return -EFAULT;
    if (count == 0) return 0;
    uint64_t res = (uint64_t)silt_sys_mem_estimated_pages();
    uint64_t total = res + 1024ULL;
    uint64_t data = res > 512ULL ? res - 512ULL : res;
    char line[96];
    size_t len = 0;
    len += statm_append_u64(line + len, total);
    line[len++] = ' ';
    len += statm_append_u64(line + len, res);
    memcpy(line + len, " 256 128 0 ", 11U);
    len += 11U;
    len += statm_append_u64(line + len, data);
    memcpy(line + len, " 0\n", 3U);
    len += 3U;
    uint64_t off = off_ov ? (uint64_t)*off_ov : d->offset;
    if (off >= len) return 0;
    size_t n = (size_t)(len - off);
    if (n > count) n = count;
    memcpy(buf, line + off, n);
    if (!off_ov) d->offset = off + n;
    return (long)n;
}

static int file_io_shm_acquire(int use_small, size_t count,
                               uint32_t* shm_out, void** map_out,
                               size_t* bytes_out, int* slot_idx_out) {
    size_t shm_bytes = use_small ? SILT_SYS_FILE_IO_SMALL_BYTES : SILT_SYS_FILE_IO_BYTES;
    SiltFileIoShmSlot* pool = use_small ? g_file_io_small_shm_pool : g_file_io_shm_pool;
    int slot_idx = -1;
    uint32_t shm = 0;
    void* mapping = (void*)-1;

    silt_sys_lock(&g_file_io_shm_lock);
    for (uint32_t i = 0; i < SILT_FILE_IO_POOL_SLOTS; i++) {
        if (!pool[i].in_use && pool[i].handle && pool[i].map) {
            pool[i].in_use = 1;
            slot_idx = (int)i;
            shm = pool[i].handle;
            mapping = pool[i].map;
            break;
        }
    }
    if (slot_idx < 0) {
        for (uint32_t i = 0; i < SILT_FILE_IO_POOL_SLOTS; i++) {
            if (!pool[i].in_use) {
                pool[i].in_use = 1;
                slot_idx = (int)i;
                shm = pool[i].handle;
                mapping = pool[i].map ? pool[i].map : (void*)-1;
                break;
            }
        }
    }
    silt_sys_unlock(&g_file_io_shm_lock);

    if (slot_idx >= 0 && (!shm || mapping == (void*)-1)) {
        uint32_t fresh = sys_shm_create(shm_bytes);
        void* fresh_map = fresh ? sys_shm_map(fresh) : (void*)-1;
        if (fresh && fresh_map != (void*)-1) {
            (void)sys_handle_set_flags(fresh, HANDLE_FLAG_CLOEXEC);
            silt_sys_lock(&g_file_io_shm_lock);
            pool[slot_idx].handle = fresh;
            pool[slot_idx].map = fresh_map;
            silt_sys_unlock(&g_file_io_shm_lock);
            shm = fresh;
            mapping = fresh_map;
        } else {
            if (fresh_map != (void*)-1) (void)sys_shm_unmap(fresh);
            else if (fresh) (void)sys_handle_close(fresh);
            silt_sys_lock(&g_file_io_shm_lock);
            pool[slot_idx].in_use = 0;
            silt_sys_unlock(&g_file_io_shm_lock);
            slot_idx = -1;
        }
    }
    if (slot_idx < 0) {
        shm_bytes = count <= 4096U ? 4096U
            : (count >= SILT_SYS_FILE_IO_BYTES ? SILT_SYS_FILE_IO_BYTES
                                               : ((count + 4095U) & ~4095U));
        shm = sys_shm_create(shm_bytes);
        mapping = shm ? sys_shm_map(shm) : (void*)-1;
        if (!shm || mapping == (void*)-1) {
            if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
            else if (shm) (void)sys_handle_close(shm);
            return -ENOMEM;
        }
    }
    *shm_out = shm;
    *map_out = mapping;
    *bytes_out = shm_bytes;
    *slot_idx_out = slot_idx;
    return 0;
}

static void file_io_shm_release(int use_small, int slot_idx, uint32_t shm) {
    if (slot_idx >= 0) {
        SiltFileIoShmSlot* pool = use_small ? g_file_io_small_shm_pool : g_file_io_shm_pool;
        silt_sys_lock(&g_file_io_shm_lock);
        pool[slot_idx].in_use = 0;
        silt_sys_unlock(&g_file_io_shm_lock);
    } else if (shm) {
        (void)sys_shm_unmap(shm);
    }
}

int silt_sys_file_read_head(uint32_t handle, uint64_t change_gen,
                            void* out, uint32_t len) {
    if (!handle || !out || len == 0U || len > SILT_SYS_FILE_IO_SMALL_BYTES) {
        return -EINVAL;
    }
    if (len <= SILT_FILE_IO_INLINE_MAX) {
        _Alignas(8) uint8_t ibuf[NEVA_SERVICE_PAYLOAD_MAX];
        NevaFileIoV1 req = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(req),
            .offset = 0,
            .data_region_handle = 0,
            .data_offset = (uint32_t)sizeof(req),
            .data_length = len,
            .flags = SILT_FILE_IO_FLAG_INLINE,
            .expected_change_generation = change_gen,
            .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
        };
        memcpy(ibuf, &req, sizeof(req));
        NevaServiceResult res = silt_sys_service_call(
            handle, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)ibuf,
            0, NEVA_INVALID_HANDLE, (uint32_t)(sizeof(req) + len),
            NEVA_DEADLINE_INFINITE);
        if (res.status == NEVA_STATUS_OK) {
            size_t got = (res.value > 0 && res.value <= len) ? (size_t)res.value : len;
            memcpy(out, ibuf + sizeof(req), got);
            return (int)got;
        }
        if (res.status != NEVA_STATUS_NOT_SUPPORTED
            && res.status != NEVA_STATUS_INVALID_ARGUMENT) {
            return -silt_sys_status_errno(res.status);
        }
    }
    uint32_t shm = 0;
    void* mapping = NULL;
    size_t shm_bytes = 0;
    int slot_idx = -1;
    int arc = file_io_shm_acquire(1, len, &shm, &mapping, &shm_bytes, &slot_idx);
    if (arc < 0) return arc;
    uint32_t transfer = sys_handle_dup(
        shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    if (!transfer) {
        file_io_shm_release(1, slot_idx, shm);
        return -ENOMEM;
    }
    NevaFileIoV1 req = {
        .magic = NEVA_FILE_IO_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(req),
        .offset = 0,
        .data_region_handle = transfer,
        .data_offset = 0,
        .data_length = len,
        .expected_change_generation = change_gen,
        .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
    };
    NevaServiceResult rd = silt_sys_service_call(
        handle, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&req,
        0, transfer, sizeof(req), NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(transfer);
    int ret;
    if (rd.status == NEVA_STATUS_OK) {
        size_t got = (rd.value > 0 && rd.value <= len) ? (size_t)rd.value : len;
        memcpy(out, mapping, got);
        ret = (int)got;
    } else {
        ret = -silt_sys_status_errno(rd.status);
    }
    file_io_shm_release(1, slot_idx, shm);
    return ret;
}

static long file_io(SiltSysDesc* d, void* buf, size_t count, int writing,
                    off_t* offset_override) {
    if (!buf && count > 0) return -EFAULT;
    if (count == 0) return 0;

    uint64_t offset = offset_override ? (uint64_t)*offset_override : d->offset;
    int is_append = writing && !offset_override && (d->status_flags & O_APPEND) != 0;
    NevaRemoteFileInfoV1 info = { 0 };
    if (!is_append && d->meta_cached) {
        info.byte_size = d->cached_size;
        info.change_generation = d->cached_change_gen;
    } else {
        int info_rc = silt_sys_query_file(d->handle, &info);
        if (info_rc < 0) return info_rc;
        d->cached_size = info.byte_size;
        d->cached_change_gen = info.change_generation;
        d->meta_cached = 1;
    }
    if (!writing) {
        if (offset >= info.byte_size) return 0;
        if (count > info.byte_size - offset) count = (size_t)(info.byte_size - offset);
    } else if (is_append) {
        offset = info.byte_size;
    }

    // Inline small-I/O fast path (avoids SHM dup/map/unmap on <=4040 B reads/writes).
    if (count <= SILT_FILE_IO_INLINE_MAX && !d->no_inline) {
        _Alignas(8) uint8_t ibuf[NEVA_SERVICE_PAYLOAD_MAX];
        int stale_retried = 0;
        for (;;) {
            NevaFileIoV1 req = {
                .magic = NEVA_FILE_IO_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(req),
                .offset = offset,
                .data_region_handle = 0,
                .data_offset = (uint32_t)sizeof(req),
                .data_length = (uint32_t)count,
                .flags = SILT_FILE_IO_FLAG_INLINE,
                .expected_change_generation = info.change_generation,
                .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
            };
            memcpy(ibuf, &req, sizeof(req));
            if (writing) memcpy(ibuf + sizeof(req), buf, count);
            uint32_t method = writing ? REMOTE_FILE_RPC_WRITE_AT : REMOTE_FILE_RPC_READ_AT;
            NevaServiceResult res = silt_sys_service_call(
                d->handle, method, (uint64_t)(uintptr_t)ibuf, 0,
                NEVA_INVALID_HANDLE, (uint32_t)(sizeof(req) + count),
                NEVA_DEADLINE_INFINITE);
            if (res.status == NEVA_STATUS_OK) {
                size_t moved = (res.value > 0 && res.value <= count)
                    ? (size_t)res.value : count;
                if (!writing) {
                    memcpy(buf, ibuf + sizeof(req), moved);
                } else {
                    info.change_generation++;
                    d->cached_change_gen = info.change_generation;
                    if (offset + moved > d->cached_size) d->cached_size = offset + moved;
                    d->meta_cached = 1;
                }
                if (!offset_override) d->offset = offset + moved;
                return (long)moved;
            }
            if (res.status == NEVA_STATUS_STALE && !stale_retried) {
                stale_retried = 1;
                d->meta_cached = 0;
                if (silt_sys_query_file(d->handle, &info) == 0) {
                    d->cached_size = info.byte_size;
                    d->cached_change_gen = info.change_generation;
                    d->meta_cached = 1;
                    if (!writing) {
                        if (offset >= info.byte_size) return 0;
                        if (count > info.byte_size - offset) {
                            count = (size_t)(info.byte_size - offset);
                        }
                    } else if (is_append) {
                        offset = info.byte_size;
                    }
                    continue;
                }
            }
            if (res.status == NEVA_STATUS_NOT_SUPPORTED
                || res.status == NEVA_STATUS_INVALID_ARGUMENT) {
                d->no_inline = 1;
                break;
            }
            return -silt_sys_status_errno(res.status);
        }
    }

    int use_small = count <= SILT_SYS_FILE_IO_SMALL_BYTES;
    uint32_t shm = 0;
    void* mapping = (void*)-1;
    size_t shm_bytes = 0;
    int slot_idx = -1;
    int arc = file_io_shm_acquire(use_small, count, &shm, &mapping, &shm_bytes, &slot_idx);
    if (arc < 0) return arc;

    size_t done = 0;
    long err = 0;
    int stale_retried = 0;
    while (done < count) {
        size_t chunk = count - done;
        if (chunk > shm_bytes) chunk = shm_bytes;
        if (writing) memcpy(mapping, (const uint8_t*)buf + done, chunk);
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            if (done == 0) err = -ENOMEM;
            break;
        }
        NevaFileIoV1 req = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(req),
            .offset = offset + done,
            .data_region_handle = transfer,
            .data_offset = 0,
            .data_length = (uint32_t)chunk,
            .expected_change_generation = info.change_generation,
            .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
        };
        uint32_t method = writing ? REMOTE_FILE_RPC_WRITE_AT : REMOTE_FILE_RPC_READ_AT;
        NevaServiceResult res = silt_sys_service_call(
            d->handle, method, (uint64_t)(uintptr_t)&req, 0, transfer,
            sizeof(req), NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(transfer);
        if ((res.status == NEVA_STATUS_STALE
             || (!writing && res.status == NEVA_STATUS_INVALID_ARGUMENT))
            && !stale_retried) {
            stale_retried = 1;
            d->meta_cached = 0;
            if (silt_sys_query_file(d->handle, &info) == 0) {
                d->cached_size = info.byte_size;
                d->cached_change_gen = info.change_generation;
                d->meta_cached = 1;
                if (!writing) {
                    if (offset + done >= info.byte_size) break;
                    if (count > info.byte_size - offset) {
                        count = (size_t)(info.byte_size - offset);
                    }
                } else if (is_append && done == 0) {
                    offset = info.byte_size;
                }
                continue;
            }
        }
        if (res.status != NEVA_STATUS_OK) {
            if (done == 0) err = -silt_sys_status_errno(res.status);
            break;
        }
        stale_retried = 0;
        if (writing) info.change_generation++;
        size_t moved = (res.value > 0 && res.value <= chunk) ? (size_t)res.value : chunk;
        if (!writing) memcpy((uint8_t*)buf + done, mapping, moved);
        done += moved;
        if (moved < chunk) break;
    }
    file_io_shm_release(use_small, slot_idx, shm);
    if (err < 0) return err;
    if (writing && done > 0) {
        d->cached_change_gen = info.change_generation;
        if (offset + done > d->cached_size) d->cached_size = offset + done;
        d->meta_cached = 1;
    }
    if (!offset_override) d->offset = offset + done;
    return (long)done;
}

static inline uint64_t fd_timeo_us_to_ns(uint64_t us) {
    if (us == 0ULL) return 0ULL;
    if (us > UINT64_MAX / 1000ULL) return UINT64_MAX;
    return us * 1000ULL;
}

static long fd_read_desc(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov) {
    silt_sys_lock(&g_silt_fd_lock);
    int status_flags = d->status_flags;
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint8_t sock_type = d->sock_type;
    uint64_t rcv_timeo_us = d->rcv_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if ((status_flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    if (!buf && count > 0) return -EFAULT;
    if (count == 0) return 0;

    switch (kind) {
        case SILT_SYS_NULL: return 0;
        case SILT_SYS_ZERO: memset(buf, 0, count); return (long)count;
        case SILT_SYS_URANDOM: return silt_sys_getrandom(buf, count, 0);
        case SILT_SYS_TTY:
        case SILT_SYS_PTY_SLAVE:
            return silt_sys_tty_read(handle, buf, count, status_flags);
        case SILT_SYS_PTY_MASTER:
            return silt_sys_pty_io(handle, buf, count, status_flags, 0);
        case SILT_SYS_PIPE_READ:
            return silt_sys_stream_io(handle, status_flags, buf, count, 0);
        case SILT_SYS_SOCKETPAIR:
            if (sock_type != 0 && sock_type != SOCK_STREAM) {
                return silt_sys_unix_seqpacket_io(d, buf, count, 0);
            }
            return silt_sys_stream_io_timeout(
                handle, status_flags, buf, count, 0,
                fd_timeo_us_to_ns(rcv_timeo_us));
        case SILT_SYS_UNIX_DGRAM:
            return silt_sys_unix_dgram_io(d, buf, count, 0);
        case SILT_SYS_NETLINK:
            return silt_sys_netlink_read(d, buf, count);
        case SILT_SYS_SOCKET:
            return silt_sys_socket_read_id_timeout(
                (int)handle, status_flags, buf, count,
                fd_timeo_us_to_ns(rcv_timeo_us));
        case SILT_SYS_SHM:
            return silt_sys_shm_io(d, buf, count, 0, off_ov);
        case SILT_SYS_EVENTFD:
            return silt_sys_eventfd_io(d, buf, count, 0);
        case SILT_SYS_TIMERFD:
            return silt_sys_timerfd_read(d, buf, count);
        case SILT_SYS_SIGNALFD:
            return silt_sys_signalfd_read(d, buf, count);
        case SILT_SYS_FILE:
            return file_io(d, buf, count, 0, off_ov);
        case SILT_SYS_PROC_STATM:
            return proc_statm_io(d, buf, count, off_ov);
        case SILT_SYS_PROC_FILE:
            return silt_sys_proc_read(d, buf, count, off_ov);
        case SILT_SYS_SYSFS_FILE:
            return silt_sys_drm_read(d, buf, count, off_ov);
        case SILT_SYS_SND_DSP:
        case SILT_SYS_SND_STAT:
            return silt_sys_snd_read(d, buf, count, off_ov);
        case SILT_SYS_DIRECTORY:
        case SILT_SYS_PROC_DIR:
        case SILT_SYS_ROOT_DIR:
        case SILT_SYS_DRM_DIR:
        case SILT_SYS_SYSFS_DIR:
            return -EISDIR;
        default:
            return -EBADF;
    }
}

static long fd_write_desc(SiltSysDesc* d, const void* buf, size_t count, off_t* off_ov) {
    silt_sys_lock(&g_silt_fd_lock);
    int status_flags = d->status_flags;
    SiltSysKind kind = d->kind;
    uint32_t handle = d->handle;
    uint32_t aux_handle = d->aux_handle;
    uint8_t sock_type = d->sock_type;
    uint64_t snd_timeo_us = d->snd_timeo_us;
    silt_sys_unlock(&g_silt_fd_lock);

    if ((status_flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (!buf && count > 0) return -EFAULT;
    if (count == 0 && kind != SILT_SYS_UNIX_DGRAM
        && !(kind == SILT_SYS_SOCKETPAIR && sock_type != 0 && sock_type != SOCK_STREAM)) {
        return 0;
    }

    switch (kind) {
        case SILT_SYS_NULL:
        case SILT_SYS_ZERO:
        case SILT_SYS_URANDOM:
            return (long)count;
        case SILT_SYS_TTY:
        case SILT_SYS_PTY_SLAVE:
            return silt_sys_tty_write(handle, buf, count, status_flags);
        case SILT_SYS_PTY_MASTER:
            return silt_sys_pty_io(handle, (void*)(uintptr_t)buf, count,
                                   status_flags, 1);
        case SILT_SYS_PIPE_WRITE:
            return silt_sys_stream_io(handle, status_flags,
                                      (void*)(uintptr_t)buf, count, 1);
        case SILT_SYS_SOCKETPAIR:
            if (sock_type != 0 && sock_type != SOCK_STREAM) {
                return silt_sys_unix_seqpacket_io(
                    d, (void*)(uintptr_t)buf, count, 1);
            }
            return silt_sys_stream_io_timeout(
                aux_handle, status_flags, (void*)(uintptr_t)buf, count, 1,
                fd_timeo_us_to_ns(snd_timeo_us));
        case SILT_SYS_UNIX_DGRAM:
            return silt_sys_unix_dgram_io(d, (void*)(uintptr_t)buf, count, 1);
        case SILT_SYS_NETLINK:
            return silt_sys_netlink_write(d, buf, count);
        case SILT_SYS_SOCKET:
            return silt_sys_socket_write_id_timeout(
                (int)handle, status_flags, buf, count,
                fd_timeo_us_to_ns(snd_timeo_us));
        case SILT_SYS_SHM:
            return silt_sys_shm_io(d, (void*)(uintptr_t)buf, count, 1, off_ov);
        case SILT_SYS_EVENTFD:
            return silt_sys_eventfd_io(d, (void*)(uintptr_t)buf, count, 1);
        case SILT_SYS_FILE:
            return file_io(d, (void*)(uintptr_t)buf, count, 1, off_ov);
        case SILT_SYS_SND_DSP:
            return silt_sys_snd_write(d, buf, count);
        default:
            return -EBADF;
    }
}

long silt_sys_read(int fd, void* buf, size_t count) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    long rc = fd_read_desc(d, buf, count, NULL);
    silt_sys_fd_release(desc_idx);
    return rc;
}

long silt_sys_write(int fd, const void* buf, size_t count) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    long rc = fd_write_desc(d, buf, count, NULL);
    silt_sys_fd_release(desc_idx);
    return rc;
}

long silt_sys_pread64(int fd, void* buf, size_t count, off_t offset) {
    if (offset < 0) return -EINVAL;
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_FILE && d->kind != SILT_SYS_SHM
        && d->kind != SILT_SYS_PROC_STATM
        && d->kind != SILT_SYS_PROC_FILE
        && d->kind != SILT_SYS_SYSFS_FILE
        && d->kind != SILT_SYS_SND_STAT) {
        silt_sys_fd_release(desc_idx);
        return -ESPIPE;
    }
    long rc = fd_read_desc(d, buf, count, &offset);
    silt_sys_fd_release(desc_idx);
    return rc;
}

long silt_sys_pwrite64(int fd, const void* buf, size_t count, off_t offset) {
    if (offset < 0) return -EINVAL;
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (d->kind != SILT_SYS_FILE && d->kind != SILT_SYS_SHM
        && d->kind != SILT_SYS_PROC_STATM
        && d->kind != SILT_SYS_PROC_FILE
        && d->kind != SILT_SYS_SYSFS_FILE
        && d->kind != SILT_SYS_SND_STAT) {
        silt_sys_fd_release(desc_idx);
        return -ESPIPE;
    }
    long rc = fd_write_desc(d, buf, count, &offset);
    silt_sys_fd_release(desc_idx);
    return rc;
}

long silt_sys_readv(int fd, const struct iovec* iov, int iovcnt) {
    if (iovcnt < 0) return -EINVAL;
    if (!iov && iovcnt > 0) return -EFAULT;
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (iovcnt > 1) {
        size_t total_req = 0;
        int nonempty = 0;
        for (int i = 0; i < iovcnt; i++) {
            if (iov[i].iov_len == 0) continue;
            nonempty++;
            if (iov[i].iov_len > SILT_SYS_FILE_IO_SMALL_BYTES - total_req) {
                total_req = SILT_SYS_FILE_IO_SMALL_BYTES + 1U;
                break;
            }
            total_req += iov[i].iov_len;
        }
        if (nonempty > 1 && total_req <= SILT_SYS_FILE_IO_SMALL_BYTES) {
            uint8_t bounce[SILT_SYS_FILE_IO_SMALL_BYTES];
            long got = fd_read_desc(d, bounce, total_req, NULL);
            if (got <= 0) {
                silt_sys_fd_release(desc_idx);
                return got;
            }
            size_t left = (size_t)got;
            size_t off = 0;
            for (int i = 0; i < iovcnt && left > 0; i++) {
                size_t l = iov[i].iov_len;
                if (l == 0) continue;
                size_t n = left < l ? left : l;
                memcpy(iov[i].iov_base, bounce + off, n);
                off += n;
                left -= n;
            }
            silt_sys_fd_release(desc_idx);
            return got;
        }
    }
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) continue;
        long rc = fd_read_desc(d, iov[i].iov_base, iov[i].iov_len, NULL);
        if (rc < 0) {
            silt_sys_fd_release(desc_idx);
            return total > 0 ? total : rc;
        }
        total += rc;
        if ((size_t)rc < iov[i].iov_len) break;
    }
    silt_sys_fd_release(desc_idx);
    return total;
}

long silt_sys_writev(int fd, const struct iovec* iov, int iovcnt) {
    if (iovcnt < 0) return -EINVAL;
    if (!iov && iovcnt > 0) return -EFAULT;
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (iovcnt > 1) {
        size_t total_req = 0;
        int nonempty = 0;
        size_t cap = (d->kind == SILT_SYS_FILE)
            ? SILT_SYS_FILE_IO_BYTES : SILT_SYS_FILE_IO_SMALL_BYTES;
        for (int i = 0; i < iovcnt; i++) {
            if (iov[i].iov_len == 0) continue;
            nonempty++;
            if (iov[i].iov_len > cap - total_req) {
                total_req = cap + 1U;
                break;
            }
            total_req += iov[i].iov_len;
        }
        if (nonempty > 1 && total_req <= SILT_SYS_FILE_IO_SMALL_BYTES) {
            uint8_t bounce[SILT_SYS_FILE_IO_SMALL_BYTES];
            size_t off = 0;
            for (int i = 0; i < iovcnt; i++) {
                if (iov[i].iov_len == 0) continue;
                memcpy(bounce + off, iov[i].iov_base, iov[i].iov_len);
                off += iov[i].iov_len;
            }
            long rc = fd_write_desc(d, bounce, off, NULL);
            silt_sys_fd_release(desc_idx);
            return rc;
        }
        if (nonempty > 1 && d->kind == SILT_SYS_FILE && total_req <= cap) {
            uint8_t* heap_buf = (uint8_t*)malloc(total_req);
            if (heap_buf) {
                size_t off = 0;
                for (int i = 0; i < iovcnt; i++) {
                    if (iov[i].iov_len == 0) continue;
                    memcpy(heap_buf + off, iov[i].iov_base, iov[i].iov_len);
                    off += iov[i].iov_len;
                }
                long rc = fd_write_desc(d, heap_buf, off, NULL);
                free(heap_buf);
                silt_sys_fd_release(desc_idx);
                return rc;
            }
        }
    }
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) continue;
        long rc = fd_write_desc(d, iov[i].iov_base, iov[i].iov_len, NULL);
        if (rc < 0) {
            silt_sys_fd_release(desc_idx);
            return total > 0 ? total : rc;
        }
        total += rc;
        if ((size_t)rc < iov[i].iov_len) break;
    }
    silt_sys_fd_release(desc_idx);
    return total;
}

long silt_sys_ioctl(int fd, unsigned long req, long arg) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    long rc = 0;
    if (req == FIONBIO) {
        const int* val = (const int*)(uintptr_t)arg;
        if (!val) {
            silt_sys_fd_release(desc_idx);
            return -EFAULT;
        }
        int on = *val;
        silt_sys_lock(&g_silt_fd_lock);
        if (on) d->status_flags |= O_NONBLOCK;
        else d->status_flags &= ~O_NONBLOCK;
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (req == FIOCLEX || req == FIONCLEX) {
        silt_sys_lock(&g_silt_fd_lock);
        if (g_silt_sys_fds[fd].desc_idx == (uint16_t)(desc_idx + 1)) {
            g_silt_sys_fds[fd].fd_flags = (req == FIOCLEX) ? FD_CLOEXEC : 0;
            fd_sync_cloexec_locked(desc_idx);
        }
        silt_sys_unlock(&g_silt_fd_lock);
        silt_sys_fd_release(desc_idx);
        return 0;
    }
    if (req == FIONREAD) {
        int* out = (int*)(uintptr_t)arg;
        if (!out) {
            silt_sys_fd_release(desc_idx);
            return -EFAULT;
        }
        silt_sys_lock(&g_silt_fd_lock);
        SiltSysKind kind = d->kind;
        uint32_t handle = d->handle;
        int meta_cached = d->meta_cached;
        uint64_t cached_size = d->cached_size;
        uint64_t cur_off = d->offset;
        silt_sys_unlock(&g_silt_fd_lock);
        switch (kind) {
            case SILT_SYS_PIPE_READ:
            case SILT_SYS_SOCKETPAIR: {
                if (!handle) {
                    *out = 0;
                    rc = 0;
                    break;
                }
                int64_t n = (int64_t)sys_rpc(
                    handle, BYTE_STREAM_RPC_READABLE_BYTES, 0, 0);
                if (n < 0) {
                    rc = -silt_sys_status_errno((NevaStatus)n);
                    break;
                }
                *out = (n > (int64_t)INT_MAX) ? INT_MAX : (int)n;
                rc = 0;
                break;
            }
            case SILT_SYS_PIPE_WRITE:
                *out = 0;
                rc = 0;
                break;
            case SILT_SYS_SOCKET: {
                short rev = 0;
                int prc = silt_sys_socket_poll_ready((int)handle, POLLIN, &rev, NULL);
                if (prc < 0) {
                    rc = prc;
                    break;
                }
                *out = (rev & POLLIN) ? 1 : 0;
                rc = 0;
                break;
            }
            case SILT_SYS_FILE: {
                uint64_t byte_size = 0;
                if (meta_cached) {
                    byte_size = cached_size;
                } else {
                    NevaRemoteFileInfoV1 info = { 0 };
                    int qrc = silt_sys_query_file(handle, &info);
                    if (qrc < 0) {
                        rc = qrc;
                        break;
                    }
                    byte_size = info.byte_size;
                }
                uint64_t rem = byte_size > cur_off ? byte_size - cur_off : 0;
                *out = rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem;
                rc = 0;
                break;
            }
            case SILT_SYS_TTY:
            case SILT_SYS_PTY_SLAVE:
            case SILT_SYS_PTY_MASTER: {
                uint32_t method = kind == SILT_SYS_PTY_MASTER
                    ? PTY_MASTER_RPC_QUERY : PTY_SLAVE_RPC_QUERY;
                NevaServiceResult res = sys_service_call(
                    handle, method, NEVA_TTY_QUERY_READINESS,
                    0, 0, 0, NEVA_DEADLINE_INFINITE);
                if (res.status != NEVA_STATUS_OK || (int64_t)res.value < 0) {
                    *out = 0;
                    rc = 0;
                    break;
                }
                *out = (res.value & NEVA_TTY_READY_READABLE) ? 1 : 0;
                rc = 0;
                break;
            }
            default:
                rc = -ENOTTY;
                break;
        }
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (d->kind == SILT_SYS_DRM) rc = silt_sys_drm_ioctl(d, req, arg);
    else if (d->kind == SILT_SYS_SND_DSP || d->kind == SILT_SYS_SND_MIXER
             || d->kind == SILT_SYS_SND_STAT) {
        rc = silt_sys_snd_ioctl(d, req, arg);
    } else if (d->kind == SILT_SYS_SOCKET || d->kind == SILT_SYS_UNIX_UNBOUND
               || d->kind == SILT_SYS_UNIX_LISTEN || d->kind == SILT_SYS_SOCKETPAIR
               || d->kind == SILT_SYS_UNIX_DGRAM || d->kind == SILT_SYS_NETLINK) {
        rc = silt_sys_net_ioctl(d, req, arg);
    } else {
        rc = silt_sys_tty_ioctl(fd, d, req, arg);
    }
    silt_sys_fd_release(desc_idx);
    return rc;
}

long silt_sys_getdents64(int fd, void* dirp, unsigned int count) {
    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_PROC_DIR) {
        long rc = silt_sys_proc_getdents(d, dirp, count);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (d->kind == SILT_SYS_ROOT_DIR) {
        long rc = silt_sys_root_getdents(d, dirp, count);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (d->kind == SILT_SYS_DRM_DIR || d->kind == SILT_SYS_SYSFS_DIR) {
        long rc = silt_sys_drm_getdents(d, dirp, count);
        silt_sys_fd_release(desc_idx);
        return rc;
    }
    if (d->kind != SILT_SYS_DIRECTORY) {
        silt_sys_fd_release(desc_idx);
        return -ENOTDIR;
    }
    if (!dirp && count > 0) {
        silt_sys_fd_release(desc_idx);
        return -EFAULT;
    }

    silt_sys_lock(&g_dir_enum_lock);
    silt_sys_lock(&g_silt_fd_lock);
    uint32_t cur_idx = (uint32_t)(d->aux_value >> 32);
    uint16_t total_entries = (uint16_t)(d->aux_value & 0xFFFFU);
    uint32_t shm = d->aux_handle;
    uint8_t* mapping = shm ? (uint8_t*)(uintptr_t)d->offset : (uint8_t*)-1;
    uint8_t dir_eof = d->dir_eof;
    uint64_t dir_cookie = d->dir_cookie;
    uint32_t dir_handle = d->handle;
    silt_sys_unlock(&g_silt_fd_lock);

    if (!shm || (cur_idx >= total_entries && !dir_eof && dir_cookie != 0)) {
        int initial = !shm;
        if (!shm) {
            shm = sys_shm_create(SILT_SYS_IO_BYTES);
            mapping = shm ? (uint8_t*)sys_shm_map(shm) : (uint8_t*)-1;
        }
        uint32_t transfer = mapping != (uint8_t*)-1 ? sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
        if (!transfer) {
            if (initial) {
                if (mapping != (uint8_t*)-1) (void)sys_shm_unmap(shm);
                else if (shm) (void)sys_handle_close(shm);
            }
            silt_sys_unlock(&g_dir_enum_lock);
            silt_sys_fd_release(desc_idx);
            return -ENOMEM;
        }
        NevaDirectoryEnumerateV1 req = {
            .magic = NEVA_DIRECTORY_ENUM_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(req),
            .entry_capacity = NEVA_FS_ENUM_MAX,
            .data_region_handle = transfer,
            .data_length = SILT_SYS_IO_BYTES,
            .flags = initial ? NEVA_ENUM_FLAG_RESTART : 0,
            .cookie = initial ? 0 : dir_cookie,
        };
        NevaServiceResult res = silt_sys_service_call(
            dir_handle, DIRECTORY_RPC_ENUMERATE, (uint64_t)(uintptr_t)&req,
            0, transfer, sizeof(req), NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(transfer);
        if (res.status != NEVA_STATUS_OK) {
            if (initial) (void)sys_shm_unmap(shm);
            silt_sys_unlock(&g_dir_enum_lock);
            silt_sys_fd_release(desc_idx);
            return -silt_sys_status_errno(res.status);
        }
        silt_sys_lock(&g_silt_fd_lock);
        d->aux_handle = shm;
        d->offset = (uint64_t)(uintptr_t)mapping;
        d->dir_cookie = req.cookie;
        d->dir_eof = (req.cookie == 0 || req.entry_count == 0) ? 1 : 0;
        cur_idx = 0;
        total_entries = req.entry_count;
        d->aux_value = (uint64_t)total_entries;
        silt_sys_unlock(&g_silt_fd_lock);
    }

    NevaDirectoryEntryV1* entries = (NevaDirectoryEntryV1*)mapping;
    unsigned int written = 0;
    while (cur_idx < total_entries) {
        NevaDirectoryEntryV1* e = &entries[cur_idx];
        if (e->name_length > NEVA_FS_COMPONENT_MAX
            || e->name_offset > SILT_SYS_IO_BYTES
            || e->name_length > SILT_SYS_IO_BYTES - e->name_offset) {
            silt_sys_unlock(&g_dir_enum_lock);
            silt_sys_fd_release(desc_idx);
            return -EIO;
        }
        size_t hdr_size = offsetof(struct dirent, d_name);
        size_t rec_len = (hdr_size + e->name_length + 1U + 7U) & ~7U;
        if (written + rec_len > count) {
            if (written == 0) {
                silt_sys_unlock(&g_dir_enum_lock);
                silt_sys_fd_release(desc_idx);
                return -EINVAL;
            }
            break;
        }
        struct dirent* out = (struct dirent*)((uint8_t*)dirp + written);
        memset(out, 0, rec_len);
        out->d_ino = e->object_id;
        out->d_off = (off_t)(cur_idx + 1U);
        out->d_reclen = (unsigned short)rec_len;
        out->d_type = e->kind == NEVA_FS_KIND_DIRECTORY ? DT_DIR
            : e->kind == NEVA_FS_KIND_FILE ? DT_REG
            : e->kind == NEVA_FS_KIND_SYMLINK ? DT_LNK : DT_UNKNOWN;
        memcpy(out->d_name, mapping + e->name_offset, e->name_length);
        out->d_name[e->name_length] = '\0';
        written += (unsigned int)rec_len;
        cur_idx++;
    }
    silt_sys_lock(&g_silt_fd_lock);
    d->aux_value = ((uint64_t)cur_idx << 32) | (uint64_t)total_entries;
    silt_sys_unlock(&g_silt_fd_lock);
    silt_sys_unlock(&g_dir_enum_lock);
    silt_sys_fd_release(desc_idx);
    return (long)written;
}

static int is_exec_inheritable_kind(SiltSysKind kind) {
    switch (kind) {
        case SILT_SYS_TTY:
        case SILT_SYS_NULL:
        case SILT_SYS_FILE:
        case SILT_SYS_DIRECTORY:
        case SILT_SYS_PIPE_READ:
        case SILT_SYS_PIPE_WRITE:
        case SILT_SYS_PTY_SLAVE:
        case SILT_SYS_PTY_MASTER:
        case SILT_SYS_URANDOM:
        case SILT_SYS_ZERO:
        case SILT_SYS_SOCKET:
        case SILT_SYS_SOCKETPAIR:
        case SILT_SYS_SHM:
        case SILT_SYS_UNIX_UNBOUND:
        case SILT_SYS_UNIX_LISTEN:
        case SILT_SYS_EVENTFD:
        case SILT_SYS_DRM_PRIME:
            return 1;
        default:
            return 0;
    }
}

static uint32_t handle_for_export(const SiltSysDesc* d) {
    if (d->kind == SILT_SYS_FILE || d->kind == SILT_SYS_DIRECTORY
        || d->kind == SILT_SYS_PIPE_READ || d->kind == SILT_SYS_PIPE_WRITE
        || d->kind == SILT_SYS_PTY_SLAVE || d->kind == SILT_SYS_PTY_MASTER
        || d->kind == SILT_SYS_SOCKET || d->kind == SILT_SYS_SOCKETPAIR
        || d->kind == SILT_SYS_SHM || d->kind == SILT_SYS_UNIX_LISTEN
        || d->kind == SILT_SYS_EVENTFD || d->kind == SILT_SYS_DRM_PRIME) {
        return d->handle;
    }
    if (d->kind == SILT_SYS_TTY) return neva_tty_handle();
    return 0;
}

int silt_sys_fd_export(SiltExecInfoV3* info) {
    if (!info) return -EINVAL;
    silt_sys_lock(&g_silt_fd_lock);
    fd_init_locked();
    info->creation_mask = (uint16_t)(g_silt_sys_umask & 0777U);
    info->working_directory.length = (uint16_t)strlen(g_silt_sys_cwd);
    if (silt_exec_string_append(
            info, g_silt_sys_cwd, info->working_directory.length,
            &info->working_directory.offset) < 0) {
        silt_sys_unlock(&g_silt_fd_lock);
        return -E2BIG;
    }

    uint16_t desc_map[SILT_SYS_DESC_MAX];
    memset(desc_map, 0, sizeof(desc_map));
    info->dyn_flags |= SILT_EXEC_DYN_FLAG_LINUX_FD_FLAGS;
    for (int fd = 0; fd < SILT_SYS_FD_MAX && fd <= (int)UINT8_MAX; fd++) {
        if (!g_silt_sys_fds[fd].desc_idx) continue;
        if ((g_silt_sys_fds[fd].fd_flags & FD_CLOEXEC) != 0) continue;
        int d_idx = (int)g_silt_sys_fds[fd].desc_idx - 1;
        SiltSysDesc* d = &g_silt_sys_descs[d_idx];
        if (d->closing || !is_exec_inheritable_kind(d->kind)) continue;
        if (desc_map[d_idx] == 0) {
            if (info->description_count >= SILT_EXEC_DESCRIPTION_MAX) {
                silt_sys_unlock(&g_silt_fd_lock);
                return -EMFILE;
            }
            uint16_t out_idx = info->description_count++;
            SiltExecDescriptionV2* target = &info->descriptions[out_idx];
            *target = (SiltExecDescriptionV2){
                .identifier = (uint8_t)out_idx,
                .kind = (uint8_t)d->kind,
                .handle = handle_for_export(d),
                .aux_handle = (d->kind == SILT_SYS_SOCKETPAIR
                               || d->kind == SILT_SYS_EVENTFD) ? d->aux_handle : 0,
                .rights = d->rights,
                .status_flags = (int32_t)(d->status_flags & (O_ACCMODE | O_APPEND | O_NONBLOCK)),
                .offset = d->offset,
            };
            if (d->path[0]) {
                size_t plen = strlen(d->path);
                if (plen > UINT16_MAX
                    || silt_exec_string_append(
                           info, d->path, plen, &target->path_offset) < 0) {
                    silt_sys_unlock(&g_silt_fd_lock);
                    return -E2BIG;
                }
                target->path_length = (uint16_t)plen;
            }
            desc_map[d_idx] = (uint16_t)(out_idx + 1U);
        }
        if (info->descriptor_count >= SILT_EXEC_DESCRIPTOR_MAX) {
            silt_sys_unlock(&g_silt_fd_lock);
            return -EMFILE;
        }
        info->descriptors[info->descriptor_count++] = (SiltExecDescriptorV2){
            .descriptor = (uint8_t)fd,
            .description = (uint8_t)(desc_map[d_idx] - 1U),
            .flags = g_silt_sys_fds[fd].fd_flags,
        };
    }
    silt_sys_unlock(&g_silt_fd_lock);
    return 0;
}

static char* g_restored_envp[65];
static char g_restored_env_strings[SILT_EXEC_STRING_BYTES];

static int is_secure_scrubbed_env(const char* entry, uint16_t len) {
    if (!entry || len < 4U) return 0;
    if (strncmp(entry, "LD_", 3U) == 0) {
        for (uint16_t i = 3U; i < len; i++) {
            if (entry[i] == '=') return 1;
        }
    }
    return 0;
}

void silt_sys_startup_init(uintptr_t exec_info_addr,
                           char*** envp_out, size_t* envc_out) {
    memset(g_restored_envp, 0, sizeof(g_restored_envp));
    size_t envc = 0;
    const SiltExecInfoV3* info = (const SiltExecInfoV3*)exec_info_addr;

    if (silt_exec_info_v3_valid(info)
        && (info->dyn_flags & SILT_EXEC_DYN_FLAG_NO_POSIX_STATE) == 0) {
        int secure = (neva_getuid() != neva_geteuid()
                      || neva_getgid() != neva_getegid());
#ifdef SILT_EXEC_DYN_FLAG_SECURE
        if ((info->dyn_flags & SILT_EXEC_DYN_FLAG_SECURE) != 0U) secure = 1;
#endif
        if (info->environment_count <= 64U
            && info->string_bytes <= SILT_EXEC_STRING_BYTES) {
            int ok = 1;
            for (uint16_t i = 0; i < info->environment_count; i++) {
                uint16_t off = info->environment[i].offset;
                uint16_t len = info->environment[i].length;
                if (off > info->string_bytes || len >= info->string_bytes - off
                    || info->strings[off + len] != '\0') {
                    ok = 0;
                    break;
                }
            }
            if (ok) {
                memcpy(g_restored_env_strings, info->strings, info->string_bytes);
                for (uint16_t i = 0; i < info->environment_count; i++) {
                    uint16_t off = info->environment[i].offset;
                    uint16_t len = info->environment[i].length;
                    char* entry = &g_restored_env_strings[off];
                    if (secure && is_secure_scrubbed_env(entry, len)) {
                        memset(entry, 0, len);
                        continue;
                    }
                    g_restored_envp[envc++] = entry;
                }
            }
        }
        uint16_t cwd_off = info->working_directory.offset;
        uint16_t cwd_len = info->working_directory.length;
        if (cwd_len > 0 && cwd_len <= NEVA_FS_PATH_MAX
            && cwd_off < info->string_bytes
            && cwd_len < info->string_bytes - cwd_off
            && info->strings[cwd_off] == '/'
            && info->strings[cwd_off + cwd_len] == '\0') {
            memcpy(g_silt_sys_cwd, &info->strings[cwd_off], cwd_len + 1U);
        }
        g_silt_sys_umask = (mode_t)(info->creation_mask & 0777U);

        if (info->description_count > 0
            && info->description_count <= SILT_EXEC_DESCRIPTION_MAX
            && info->descriptor_count <= SILT_EXEC_DESCRIPTOR_MAX) {
            _Static_assert(SILT_SYS_DESC_MAX > UINT8_MAX && SILT_SYS_FD_MAX > UINT8_MAX,
                           "fd tables exceed uint8 exec limits");
            // g_silt_sys_fds and g_silt_sys_descs are demand-zero .bss; skip
            // eager memset so startup avoids 144 dead page faults (SILT-C03).
            if (g_silt_sys_fd_ready) {
                memset(g_silt_sys_fds, 0, sizeof(g_silt_sys_fds));
                memset(g_silt_sys_descs, 0, sizeof(g_silt_sys_descs));
            }
            for (uint16_t i = 0; i < info->description_count; i++) {
                const SiltExecDescriptionV2* src = &info->descriptions[i];
                if (!is_exec_inheritable_kind((SiltSysKind)src->kind)) {
                    continue;
                }
                SiltSysDesc* dst = &g_silt_sys_descs[src->identifier];
                int sf;
                if ((info->dyn_flags & SILT_EXEC_DYN_FLAG_LINUX_FD_FLAGS) != 0) {
                    sf = (int)src->status_flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
                } else {
                    sf = (int)(src->status_flags & O_ACCMODE);
                    if ((src->status_flags & 0x0008) != 0) sf |= O_APPEND;
                    if ((src->status_flags & 0x4000) != 0) sf |= O_NONBLOCK;
                }
                *dst = (SiltSysDesc){
                    .kind = (SiltSysKind)src->kind,
                    .handle = src->handle,
                    .aux_handle = src->aux_handle,
                    .rights = src->rights,
                    .status_flags = sf,
                    .dir_writable = 2U,
                    .offset = src->offset,
                };
                if (dst->kind == SILT_SYS_SOCKET) {
                    __atomic_fetch_add(&g_silt_open_tcp_sockets, 1U, __ATOMIC_RELAXED);
                }
                if (dst->kind == SILT_SYS_SHM && dst->handle != 0) {
                    NevaVmObjectInfoV1 vmo_info = { 0 };
                    if ((NevaStatus)(int64_t)sys_rpc(
                            dst->handle, VM_OBJECT_RPC_QUERY,
                            (uint64_t)(uintptr_t)&vmo_info, sizeof(vmo_info))
                        == NEVA_STATUS_OK) {
                        dst->aux_value = vmo_info.size_bytes;
                    }
                }
                if (src->path_length > 0 && src->path_length <= NEVA_FS_PATH_MAX
                    && src->path_offset < info->string_bytes
                    && src->path_length < info->string_bytes - src->path_offset
                    && info->strings[src->path_offset + src->path_length] == '\0') {
                    memcpy(dst->path, &info->strings[src->path_offset],
                           src->path_length + 1U);
                }
            }
            for (uint16_t i = 0; i < info->descriptor_count; i++) {
                const SiltExecDescriptorV2* src = &info->descriptors[i];
                if (g_silt_sys_descs[src->description].kind == SILT_SYS_FREE) {
                    continue;
                }
                g_silt_sys_fds[src->descriptor] = (SiltSysFd){
                    .desc_idx = (uint16_t)(src->description + 1U),
                    .fd_flags = src->flags,
                };
                if ((int)src->descriptor >= g_silt_fd_hi) {
                    g_silt_fd_hi = (int)src->descriptor + 1;
                }
                g_silt_sys_descs[src->description].references++;
            }
            g_silt_sys_fd_ready = 1;
        }
    }

    silt_sys_fd_init();
    if (envp_out) *envp_out = g_restored_envp;
    if (envc_out) *envc_out = envc;
}

void silt_sys_init_self_exe(const char* argv0) {
    // Defer $PATH walk until /proc/self/exe is actually read (SILT-C05).
    g_silt_sys_exe[0] = '\0';
    g_silt_sys_argv0[0] = '\0';
    __atomic_store_n(&g_silt_sys_exe_resolved, 0, __ATOMIC_RELAXED);
    if (!argv0 || !argv0[0]) return;
    size_t len = strnlen(argv0, NEVA_FS_PATH_MAX);
    memcpy(g_silt_sys_argv0, argv0, len);
    g_silt_sys_argv0[len] = '\0';
}

const char* silt_sys_get_self_exe(void) {
    if (__builtin_expect(
            __atomic_load_n(&g_silt_sys_exe_resolved, __ATOMIC_ACQUIRE), 1)) {
        return g_silt_sys_exe;
    }
    char resolved[NEVA_FS_PATH_MAX + 1U];
    resolved[0] = '\0';
    const char* argv0 = g_silt_sys_argv0;
    if (argv0[0]) {
        if (strchr(argv0, '/') != NULL) {
            if (silt_sys_resolve_at_path(AT_FDCWD, argv0, resolved) < 0) {
                resolved[0] = '\0';
            }
        } else {
            size_t alen = strlen(argv0);
            const char* path_env = getenv("PATH");
            if (!path_env || !path_env[0]) path_env = "/bin:/usr/bin";
            const char* cursor = path_env;
            int found = 0;
            while (*cursor) {
                const char* colon = strchr(cursor, ':');
                size_t dlen = colon ? (size_t)(colon - cursor) : strlen(cursor);
                if (dlen > 0 && dlen + 1U + alen <= NEVA_FS_PATH_MAX) {
                    char cand[NEVA_FS_PATH_MAX + 1U];
                    memcpy(cand, cursor, dlen);
                    if (cand[dlen - 1U] != '/') cand[dlen++] = '/';
                    if (dlen + alen <= NEVA_FS_PATH_MAX) {
                        memcpy(cand + dlen, argv0, alen);
                        cand[dlen + alen] = '\0';
                        if (silt_sys_faccessat(AT_FDCWD, cand, X_OK, 0) == 0
                            && silt_sys_resolve_at_path(AT_FDCWD, cand,
                                                        resolved) == 0) {
                            found = 1;
                            break;
                        }
                    }
                }
                if (!colon) break;
                cursor = colon + 1;
            }
            if (!found && 5U + alen <= NEVA_FS_PATH_MAX) {
                memcpy(resolved, "/bin/", 5U);
                memcpy(resolved + 5U, argv0, alen + 1U);
            }
        }
    }
    silt_sys_lock(&g_self_exe_lock);
    if (!__atomic_load_n(&g_silt_sys_exe_resolved, __ATOMIC_RELAXED)) {
        memcpy(g_silt_sys_exe, resolved, sizeof(g_silt_sys_exe));
        __atomic_store_n(&g_silt_sys_exe_resolved, 1, __ATOMIC_RELEASE);
    }
    silt_sys_unlock(&g_self_exe_lock);
    return g_silt_sys_exe;
}
