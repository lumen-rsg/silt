#include "silt_sys_internal.h"

#include "display_service.h"
#include "logical_device.h"

#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define DRM_MAJOR_NUM  226U
#define DRM_MINOR_NUM  128U
#define DRM_RDEV_NUM   (((dev_t)DRM_MAJOR_NUM << 8) | (dev_t)DRM_MINOR_NUM)

#define DRM_IOC_SIZE(nr) (((nr) >> 16) & 0x3FFFUL)
#define DRM_IOC_TYPE(nr) (((nr) >> 8) & 0xFFUL)
#define DRM_IOC_NR(nr)   ((nr) & 0xFFUL)

#define DRM_IOCTL_BASE_TYPE 0x64UL // 'd'

#define DRM_NR_VERSION                 0x00UL
#define DRM_NR_GEM_CLOSE               0x09UL
#define DRM_NR_GET_CAP                 0x0CUL
#define DRM_NR_PRIME_HANDLE_TO_FD      0x2DUL
#define DRM_NR_PRIME_FD_TO_HANDLE      0x2EUL
#define DRM_NR_VIRTGPU_MAP             0x41UL
#define DRM_NR_VIRTGPU_EXECBUFFER      0x42UL
#define DRM_NR_VIRTGPU_GETPARAM        0x43UL
#define DRM_NR_VIRTGPU_RESOURCE_CREATE 0x44UL
#define DRM_NR_VIRTGPU_RESOURCE_INFO   0x45UL
#define DRM_NR_VIRTGPU_TRANSFER_FROM   0x46UL
#define DRM_NR_VIRTGPU_TRANSFER_TO     0x47UL
#define DRM_NR_VIRTGPU_WAIT            0x48UL
#define DRM_NR_VIRTGPU_GET_CAPS        0x49UL
#define DRM_NR_VIRTGPU_CREATE_BLOB     0x4AUL
#define DRM_NR_VIRTGPU_CONTEXT_INIT    0x4BUL

#define DRM_CAP_DUMB_BUFFER_ID         1ULL
#define DRM_CAP_PRIME_ID               5ULL
#define DRM_CAP_TIMESTAMP_MONOTONIC_ID 6ULL
#define DRM_PRIME_CAP_IMPORT_BIT       0x1ULL
#define DRM_PRIME_CAP_EXPORT_BIT       0x2ULL

#define VIRTGPU_PARAM_3D_FEATURES_ID         1ULL
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX_ID    2ULL
#define VIRTGPU_PARAM_RESOURCE_BLOB_ID       3ULL
#define VIRTGPU_PARAM_HOST_VISIBLE_ID        4ULL
#define VIRTGPU_PARAM_CROSS_DEVICE_ID        5ULL
#define VIRTGPU_PARAM_CONTEXT_INIT_ID        6ULL
#define VIRTGPU_PARAM_SUPPORTED_CAPSETS_ID   7ULL
#define VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME_ID 8ULL
#define VIRTGPU_PARAM_GUEST_VRAM_ID          9ULL

#define VIRTGPU_EXECBUF_FENCE_FD_IN_BIT  0x01U
#define VIRTGPU_EXECBUF_FENCE_FD_OUT_BIT 0x02U
#define VIRTGPU_EXECBUF_RING_IDX_BIT     0x04U

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID_VAL       0x0001ULL
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS_VAL       0x0002ULL
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK_VAL 0x0003ULL
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME_VAL      0x0004ULL
#define VIRTGPU_CONTEXT_INIT_CAPSET_ID_MASK       0x000000FFU

#define SILT_DRM_MAX_CLIENTS 16U
#define SILT_DRM_MAX_BOS     512U

typedef struct {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char* name;
    size_t date_len;
    char* date;
    size_t desc_len;
    char* desc;
} SiltDrmVersion;

typedef struct {
    uint32_t handle;
    uint32_t pad;
} SiltDrmGemClose;

typedef struct {
    uint64_t capability;
    uint64_t value;
} SiltDrmGetCap;

typedef struct {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
} SiltDrmPrimeHandle;

typedef struct {
    uint64_t offset;
    uint32_t handle;
    uint32_t pad;
} SiltVirtgpuMap;

typedef struct {
    uint32_t flags;
    uint32_t size;
    uint64_t command;
    uint64_t bo_handles;
    uint32_t num_bo_handles;
    int32_t fence_fd;
    uint32_t ring_idx;
    uint32_t syncobj_stride;
    uint32_t num_in_syncobjs;
    uint32_t num_out_syncobjs;
    uint64_t in_syncobjs;
    uint64_t out_syncobjs;
} SiltVirtgpuExecbuffer;

typedef struct {
    uint64_t param;
    uint64_t value;
} SiltVirtgpuGetparam;

typedef struct {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t stride;
} SiltVirtgpuResourceCreate;

typedef struct {
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t blob_mem;
} SiltVirtgpuResourceInfo;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
} SiltVirtgpuBox;

typedef struct {
    uint32_t bo_handle;
    SiltVirtgpuBox box;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
} SiltVirtgpuTransfer3D;

typedef struct {
    uint32_t handle;
    uint32_t flags;
} SiltVirtgpuWait;

typedef struct {
    uint32_t cap_set_id;
    uint32_t cap_set_ver;
    uint64_t addr;
    uint32_t size;
    uint32_t pad;
} SiltVirtgpuGetCaps;

typedef struct {
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint64_t size;
    uint32_t pad;
    uint32_t cmd_size;
    uint64_t cmd;
    uint64_t blob_id;
} SiltVirtgpuResourceCreateBlob;

typedef struct {
    uint64_t param;
    uint64_t value;
} SiltVirtgpuContextSetParam;

typedef struct {
    uint32_t num_params;
    uint32_t pad;
    uint64_t ctx_set_params;
} SiltVirtgpuContextInit;

typedef struct {
    uint8_t in_use;
    uint8_t imported;
    uint8_t is_blob;
    uint32_t refcount;
    uint32_t handle;
    uint32_t res_id;
    uint32_t target;
    uint32_t size;
    uint32_t stride;
    uint32_t blob_mem;
    uint32_t vmo;
    uint8_t* cpu_map;
} SiltDrmBo;

typedef struct {
    uint8_t in_use;
    uint32_t owner_pid;
    uint32_t ctx_id;
    uint32_t cmd_vmo;
    uint8_t* cmd_map;
    uint32_t cmd_bytes;
    SiltDrmBo bos[SILT_DRM_MAX_BOS];
} SiltDrmClient;

static SiltSysLock g_drm_lock;
static int g_gpu_probed;
static int g_gpu_avail;
static uint32_t g_gpu_handle;
static NevaGpuInfoV1 g_gpu_info;
static SiltDrmClient* g_drm_clients[SILT_DRM_MAX_CLIENTS];

static const char g_sysfs_uevent[] =
    "DRIVER=virtio_gpu\n"
    "OF_FULLNAME=/virtio-gpu\n"
    "OF_COMPATIBLE_N=1\n"
    "OF_COMPATIBLE_0=virtio,gpu\n";

static const char g_sysfs_subsystem_target[] = "../../../../bus/platform";

static size_t drm_page_align(size_t n) {
    return (n + USER_PAGE_SIZE - 1U) & ~(size_t)(USER_PAGE_SIZE - 1U);
}

void silt_sys_drm_after_fork_child(void) {
    silt_sys_lock_reset(&g_drm_lock);
}

static int gpu_probe_available(void) {
    silt_sys_lock(&g_drm_lock);
    if (g_gpu_probed) {
        int avail = g_gpu_avail;
        silt_sys_unlock(&g_drm_lock);
        return avail;
    }
    silt_sys_unlock(&g_drm_lock);

    int avail = 0;
    uint32_t gpu_h = NEVA_INVALID_HANDLE;
    NevaGpuInfoV1 info = { 0 };
    NevaStartupHandleV1 rec = { 0 };
    if (neva_startup_find("gpu", &rec) == NEVA_STATUS_OK && rec.handle) {
        NevaServiceResult res = silt_sys_service_call(
            rec.handle, GPU_DRIVER_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
            NEVA_DEADLINE_INFINITE);
        if (res.status == NEVA_STATUS_OK
            && info.magic == NEVA_GPU_INFO_MAGIC
            && info.virgl_3d != 0U) {
            avail = 1;
            gpu_h = rec.handle;
        }
    }

    silt_sys_lock(&g_drm_lock);
    g_gpu_avail = avail;
    g_gpu_handle = gpu_h;
    g_gpu_info = info;
    g_gpu_probed = 1;
    silt_sys_unlock(&g_drm_lock);
    return avail;
}

typedef enum {
    DRM_PATH_NONE = 0,
    DRM_PATH_DEV_DRI,
    DRM_PATH_DEV_RENDER,
    DRM_PATH_SYS,
    DRM_PATH_SYS_DEV,
    DRM_PATH_SYS_DEV_CHAR,
    DRM_PATH_SYS_NODE,
    DRM_PATH_SYS_DEVICE,
    DRM_PATH_SYS_DEVICE_DRM,
    DRM_PATH_SYS_SUBSYSTEM,
    DRM_PATH_SYS_UEVENT,
} DrmSynthPath;

static DrmSynthPath classify_drm_path(const char* norm) {
    if (!norm) return DRM_PATH_NONE;
    if (strcmp(norm, "/dev/dri") == 0) return DRM_PATH_DEV_DRI;
    if (strcmp(norm, "/dev/dri/renderD128") == 0) return DRM_PATH_DEV_RENDER;
    if (strcmp(norm, "/sys") == 0) return DRM_PATH_SYS;
    if (strcmp(norm, "/sys/dev") == 0) return DRM_PATH_SYS_DEV;
    if (strcmp(norm, "/sys/dev/char") == 0) return DRM_PATH_SYS_DEV_CHAR;
    if (strcmp(norm, "/sys/dev/char/226:128") == 0) return DRM_PATH_SYS_NODE;
    if (strcmp(norm, "/sys/dev/char/226:128/device") == 0) return DRM_PATH_SYS_DEVICE;
    if (strcmp(norm, "/sys/dev/char/226:128/device/drm") == 0) return DRM_PATH_SYS_DEVICE_DRM;
    if (strcmp(norm, "/sys/dev/char/226:128/device/subsystem") == 0) return DRM_PATH_SYS_SUBSYSTEM;
    if (strcmp(norm, "/sys/dev/char/226:128/device/uevent") == 0) return DRM_PATH_SYS_UEVENT;
    return DRM_PATH_NONE;
}

int silt_sys_drm_is_path(const char* norm) {
    if (classify_drm_path(norm) != DRM_PATH_NONE) return 1;
    if (norm && (strncmp(norm, "/dev/dri/", 9U) == 0
                 || strncmp(norm, "/sys/dev/char/226:128/", 22U) == 0)) {
        return 1;
    }
    return 0;
}

size_t silt_sys_drm_uevent_size(void) {
    return sizeof(g_sysfs_uevent) - 1U;
}

static void fill_drm_dir_stat(struct stat* st, ino_t ino) {
    memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_mode = S_IFDIR | 0755;
    st->st_nlink = 2;
    st->st_blksize = 4096;
}

static void fill_drm_render_stat(struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_ino = 0x2260080ULL;
    st->st_mode = S_IFCHR | 0666;
    st->st_nlink = 1;
    st->st_rdev = DRM_RDEV_NUM;
    st->st_blksize = 4096;
}

static void fill_sysfs_uevent_stat(struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_ino = 0x2260101ULL;
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = (off_t)(sizeof(g_sysfs_uevent) - 1U);
    st->st_blksize = 4096;
}

long silt_sys_drm_stat(const char* norm, struct stat* st, int flags) {
    if (!gpu_probe_available()) return -ENOENT;
    DrmSynthPath kind = classify_drm_path(norm);
    switch (kind) {
        case DRM_PATH_DEV_DRI:
        case DRM_PATH_SYS:
        case DRM_PATH_SYS_DEV:
        case DRM_PATH_SYS_DEV_CHAR:
        case DRM_PATH_SYS_NODE:
        case DRM_PATH_SYS_DEVICE:
        case DRM_PATH_SYS_DEVICE_DRM:
            fill_drm_dir_stat(st, 0x2260000ULL + (ino_t)kind);
            return 0;
        case DRM_PATH_DEV_RENDER:
            fill_drm_render_stat(st);
            return 0;
        case DRM_PATH_SYS_SUBSYSTEM:
            memset(st, 0, sizeof(*st));
            st->st_ino = 0x2260100ULL;
            if ((flags & AT_SYMLINK_NOFOLLOW) != 0) {
                st->st_mode = S_IFLNK | 0777;
                st->st_size = (off_t)(sizeof(g_sysfs_subsystem_target) - 1U);
            } else {
                st->st_mode = S_IFDIR | 0555;
            }
            st->st_nlink = 1;
            st->st_blksize = 4096;
            return 0;
        case DRM_PATH_SYS_UEVENT:
            fill_sysfs_uevent_stat(st);
            return 0;
        default:
            return -ENOENT;
    }
}

long silt_sys_drm_fstat(SiltSysDesc* d, struct stat* st) {
    if (!d || !st) return -EBADF;
    if (d->kind == SILT_SYS_DRM) {
        fill_drm_render_stat(st);
        return 0;
    }
    if (d->kind == SILT_SYS_DRM_DIR || d->kind == SILT_SYS_SYSFS_DIR) {
        fill_drm_dir_stat(st, 0x2260000ULL + (ino_t)d->aux_value);
        return 0;
    }
    if (d->kind == SILT_SYS_SYSFS_FILE) {
        fill_sysfs_uevent_stat(st);
        return 0;
    }
    if (d->kind == SILT_SYS_DRM_PRIME) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0600;
        st->st_nlink = 1;
        st->st_size = (off_t)d->aux_value;
        st->st_blksize = 4096;
        return 0;
    }
    return -EBADF;
}

long silt_sys_drm_access(const char* norm, int mode) {
    if (!gpu_probe_available()) return -ENOENT;
    DrmSynthPath kind = classify_drm_path(norm);
    if (kind == DRM_PATH_NONE) return -ENOENT;
    if (kind == DRM_PATH_DEV_RENDER) {
        return (mode & X_OK) ? -EACCES : 0;
    }
    if (kind == DRM_PATH_SYS_UEVENT) {
        return (mode & (W_OK | X_OK)) ? -EACCES : 0;
    }
    return (mode & W_OK) ? -EACCES : 0;
}

long silt_sys_drm_readlink(const char* norm, char* buf, size_t bufsiz) {
    if (!gpu_probe_available()) return -ENOENT;
    DrmSynthPath kind = classify_drm_path(norm);
    if (kind == DRM_PATH_SYS_SUBSYSTEM) {
        size_t len = sizeof(g_sysfs_subsystem_target) - 1U;
        size_t n = len < bufsiz ? len : bufsiz;
        if (n > 0U) memcpy(buf, g_sysfs_subsystem_target, n);
        return (long)n;
    }
    if (kind == DRM_PATH_NONE) return -ENOENT;
    return -EINVAL;
}

static int alloc_drm_client(void) {
    SiltDrmClient* fresh = (SiltDrmClient*)calloc(1, sizeof(*fresh));
    if (!fresh) return -ENOMEM;
    fresh->in_use = 1U;
    fresh->owner_pid = (uint32_t)sys_getpid();
    int slot = -1;
    silt_sys_lock(&g_drm_lock);
    for (uint32_t i = 0; i < SILT_DRM_MAX_CLIENTS; i++) {
        if (!g_drm_clients[i]) {
            g_drm_clients[i] = fresh;
            slot = (int)i;
            break;
        }
    }
    silt_sys_unlock(&g_drm_lock);
    if (slot < 0) {
        free(fresh);
        return -EMFILE;
    }
    return slot;
}

static int ensure_drm_ctx(SiltDrmClient* c, uint32_t context_init) {
    silt_sys_lock(&g_drm_lock);
    if (!c->in_use) {
        silt_sys_unlock(&g_drm_lock);
        return -EBADF;
    }
    if (c->ctx_id != 0U) {
        silt_sys_unlock(&g_drm_lock);
        return 0;
    }
    silt_sys_unlock(&g_drm_lock);

    NevaGpuCtxCreateV1 req = {
        .magic = NEVA_GPU_CTX_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(req),
        .context_init = context_init,
    };
    const char* dbg = (context_init != 0U) ? "silt-venus" : "silt-virgl";
    req.name_len = 10U;
    memcpy(req.name, dbg, 10U);
    NevaServiceResult res = silt_sys_service_call(
        g_gpu_handle, GPU_DRIVER_RPC_CTX_CREATE,
        (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK || !res.handle || req.ctx_id == 0U
        || req.cmd_vmo_bytes == 0U) {
        if (res.handle) (void)sys_handle_close(res.handle);
        return -silt_sys_status_errno(res.status);
    }

    (void)sys_handle_set_flags(res.handle, HANDLE_FLAG_CLOEXEC);
    int64_t mapped = sys_mmap_raw(
        NULL, req.cmd_vmo_bytes, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_DONTFORK, res.handle, 0ULL);
    if (mapped < (int64_t)USER_MMAP_BASE) {
        NevaGpuCtxDestroyV1 destroy = {
            .magic = NEVA_GPU_CTX_DESTROY_MAGIC,
            .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
            .size = sizeof(destroy),
            .ctx_id = req.ctx_id,
        };
        (void)silt_sys_service_call(
            g_gpu_handle, GPU_DRIVER_RPC_CTX_DESTROY,
            (uint64_t)(uintptr_t)&destroy, 0, 0, sizeof(destroy),
            NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(res.handle);
        return -ENOMEM;
    }

    int winner = 0;
    int alive = 0;
    silt_sys_lock(&g_drm_lock);
    alive = c->in_use;
    if (alive && c->ctx_id == 0U) {
        c->ctx_id = req.ctx_id;
        c->cmd_vmo = res.handle;
        c->cmd_map = (uint8_t*)(uintptr_t)mapped;
        c->cmd_bytes = req.cmd_vmo_bytes;
        winner = 1;
    }
    silt_sys_unlock(&g_drm_lock);

    if (!winner) {
        (void)sys_munmap((void*)(uintptr_t)mapped, req.cmd_vmo_bytes);
        (void)sys_handle_close(res.handle);
        NevaGpuCtxDestroyV1 destroy = {
            .magic = NEVA_GPU_CTX_DESTROY_MAGIC,
            .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
            .size = sizeof(destroy),
            .ctx_id = req.ctx_id,
        };
        (void)silt_sys_service_call(
            g_gpu_handle, GPU_DRIVER_RPC_CTX_DESTROY,
            (uint64_t)(uintptr_t)&destroy, 0, 0, sizeof(destroy),
            NEVA_DEADLINE_INFINITE);
        return alive ? 0 : -EBADF;
    }
    return 0;
}

long silt_sys_drm_open(const char* norm, int flags) {
    if (!gpu_probe_available()) return -ENOENT;
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;

    int fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int status_flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
    DrmSynthPath kind = classify_drm_path(norm);

    if (kind == DRM_PATH_DEV_RENDER) {
        if ((flags & O_DIRECTORY) != 0) return -ENOTDIR;
        int client_idx = alloc_drm_client();
        if (client_idx < 0) return client_idx;
        int d = silt_sys_desc_alloc(SILT_SYS_DRM, (uint32_t)client_idx,
                                    HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE,
                                    status_flags, norm);
        if (d < 0) {
            SiltSysDesc tmp = { .kind = SILT_SYS_DRM, .handle = (uint32_t)client_idx };
            silt_sys_drm_close(&tmp);
            return d;
        }
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) {
            silt_sys_desc_release(d);
            return fd;
        }
        return fd;
    }

    if (kind == DRM_PATH_SYS_UEVENT) {
        if ((flags & O_DIRECTORY) != 0) return -ENOTDIR;
        if ((flags & O_ACCMODE) != O_RDONLY) return -EACCES;
        int d = silt_sys_desc_alloc(SILT_SYS_SYSFS_FILE, 0U,
                                    HANDLE_RIGHT_READ, status_flags, norm);
        if (d < 0) return d;
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) {
            silt_sys_desc_release(d);
            return fd;
        }
        return fd;
    }

    if (kind == DRM_PATH_DEV_DRI || kind == DRM_PATH_SYS
        || kind == DRM_PATH_SYS_DEV || kind == DRM_PATH_SYS_DEV_CHAR
        || kind == DRM_PATH_SYS_NODE || kind == DRM_PATH_SYS_DEVICE
        || kind == DRM_PATH_SYS_DEVICE_DRM) {
        if ((flags & O_ACCMODE) != O_RDONLY) return -EISDIR;
        SiltSysKind sk = (kind == DRM_PATH_DEV_DRI)
            ? SILT_SYS_DRM_DIR : SILT_SYS_SYSFS_DIR;
        int d = silt_sys_desc_alloc(sk, 0U, HANDLE_RIGHT_READ, status_flags, norm);
        if (d < 0) return d;
        g_silt_sys_descs[d].aux_value = (uint64_t)kind;
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) {
            silt_sys_desc_release(d);
            return fd;
        }
        return fd;
    }

    return -ENOENT;
}

long silt_sys_drm_read(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov) {
    if (!d || d->kind != SILT_SYS_SYSFS_FILE) return -EINVAL;
    size_t len = sizeof(g_sysfs_uevent) - 1U;
    uint64_t off = off_ov ? (uint64_t)*off_ov : d->offset;
    if (off >= len) return 0;
    size_t n = len - (size_t)off;
    if (n > count) n = count;
    memcpy(buf, g_sysfs_uevent + off, n);
    if (!off_ov) d->offset = off + n;
    return (long)n;
}

static int append_dirent(void* dirp, unsigned int count, unsigned int* written,
                         ino_t ino, off_t next_off, unsigned char dtype,
                         const char* name) {
    size_t nlen = strlen(name);
    size_t hdr = offsetof(struct dirent, d_name);
    size_t rec_len = (hdr + nlen + 1U + 7U) & ~7U;
    if (*written + rec_len > count) return 0;
    struct dirent* ent = (struct dirent*)((uint8_t*)dirp + *written);
    memset(ent, 0, rec_len);
    ent->d_ino = ino;
    ent->d_off = next_off;
    ent->d_reclen = (unsigned short)rec_len;
    ent->d_type = dtype;
    memcpy(ent->d_name, name, nlen + 1U);
    *written += (unsigned int)rec_len;
    return 1;
}

long silt_sys_drm_getdents(SiltSysDesc* d, void* dirp, unsigned int count) {
    if (!d || !dirp) return -EFAULT;
    DrmSynthPath kind = (DrmSynthPath)d->aux_value;
    const char* names[5] = { ".", "..", NULL, NULL, NULL };
    unsigned char types[5] = { DT_DIR, DT_DIR, DT_UNKNOWN, DT_UNKNOWN, DT_UNKNOWN };
    uint32_t total = 2U;

    if (kind == DRM_PATH_DEV_DRI) {
        names[2] = "renderD128";
        types[2] = DT_CHR;
        total = 3U;
    } else if (kind == DRM_PATH_SYS) {
        names[2] = "dev";
        types[2] = DT_DIR;
        total = 3U;
    } else if (kind == DRM_PATH_SYS_DEV) {
        names[2] = "char";
        types[2] = DT_DIR;
        total = 3U;
    } else if (kind == DRM_PATH_SYS_DEV_CHAR) {
        names[2] = "226:128";
        types[2] = DT_DIR;
        total = 3U;
    } else if (kind == DRM_PATH_SYS_NODE) {
        names[2] = "device";
        types[2] = DT_DIR;
        total = 3U;
    } else if (kind == DRM_PATH_SYS_DEVICE) {
        names[2] = "drm";
        types[2] = DT_DIR;
        names[3] = "uevent";
        types[3] = DT_REG;
        names[4] = "subsystem";
        types[4] = DT_LNK;
        total = 5U;
    } else if (kind == DRM_PATH_SYS_DEVICE_DRM) {
        names[2] = "renderD128";
        types[2] = DT_DIR;
        total = 3U;
    }

    unsigned int written = 0U;
    while (d->offset < total) {
        uint32_t idx = (uint32_t)d->offset;
        if (!append_dirent(dirp, count, &written,
                           0x2260200ULL + idx, (off_t)(idx + 1U),
                           types[idx], names[idx])) {
            return written > 0U ? (long)written : -EINVAL;
        }
        d->offset = idx + 1U;
    }
    return (long)written;
}

static SiltDrmClient* get_drm_client(const SiltSysDesc* d) {
    if (!d || d->kind != SILT_SYS_DRM || d->handle >= SILT_DRM_MAX_CLIENTS) {
        return NULL;
    }
    SiltDrmClient* c = g_drm_clients[d->handle];
    return (c && c->in_use) ? c : NULL;
}

static SiltDrmBo* find_bo_locked(SiltDrmClient* c, uint32_t handle) {
    if (handle == 0U || handle > SILT_DRM_MAX_BOS) return NULL;
    SiltDrmBo* bo = &c->bos[handle - 1U];
    return bo->in_use ? bo : NULL;
}

static int ensure_bo_vmo_locked(SiltDrmBo* bo) {
    if (bo->vmo) return 0;
    if (bo->is_blob) return -EINVAL;
    size_t sz = drm_page_align(bo->size ? bo->size : USER_PAGE_SIZE);
    int64_t vmo = sys_vmo_create_anonymous(
        sz, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (vmo <= 0 || vmo > UINT32_MAX) return -ENOMEM;
    (void)sys_handle_set_flags((uint32_t)vmo, HANDLE_FLAG_CLOEXEC);
    int64_t mapped = sys_mmap_raw(
        NULL, sz, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_DONTFORK, (uint32_t)vmo, 0ULL);
    if (mapped < (int64_t)USER_MMAP_BASE) {
        (void)sys_handle_close((uint32_t)vmo);
        return -ENOMEM;
    }
    bo->vmo = (uint32_t)vmo;
    bo->cpu_map = (uint8_t*)(uintptr_t)mapped;
    return 0;
}

static void release_bo_resources(SiltDrmBo* bo, uint32_t ctx_id,
                                 int unref_driver) {
    if (bo->cpu_map) {
        size_t sz = drm_page_align(bo->size ? bo->size : USER_PAGE_SIZE);
        (void)sys_munmap(bo->cpu_map, sz);
    }
    if (bo->vmo) (void)sys_handle_close(bo->vmo);
    if (unref_driver && !bo->imported && bo->res_id && g_gpu_handle) {
        NevaGpuResourceOpV1 op = {
            .magic = NEVA_GPU_RES_OP_MAGIC,
            .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
            .size = sizeof(op),
            .ctx_id = ctx_id,
            .res_id = bo->res_id,
        };
        (void)silt_sys_service_call(
            g_gpu_handle, GPU_DRIVER_RPC_RESOURCE_UNREF,
            (uint64_t)(uintptr_t)&op, 0, 0, sizeof(op),
            NEVA_DEADLINE_INFINITE);
    }
    memset(bo, 0, sizeof(*bo));
}

void silt_sys_drm_close(SiltSysDesc* d) {
    if (!d || d->kind != SILT_SYS_DRM || d->handle >= SILT_DRM_MAX_CLIENTS) {
        return;
    }
    silt_sys_lock(&g_drm_lock);
    SiltDrmClient* c = g_drm_clients[d->handle];
    if (!c || !c->in_use) {
        silt_sys_unlock(&g_drm_lock);
        return;
    }
    int is_owner = ((uint32_t)sys_getpid() == c->owner_pid);
    g_drm_clients[d->handle] = NULL;
    c->in_use = 0U;
    silt_sys_unlock(&g_drm_lock);

    for (uint32_t i = 0; i < SILT_DRM_MAX_BOS; i++) {
        if (c->bos[i].in_use) {
            release_bo_resources(&c->bos[i], c->ctx_id, 0);
        }
    }
    if (c->cmd_map && c->cmd_bytes > 0U) {
        (void)sys_munmap(c->cmd_map, c->cmd_bytes);
    }
    if (c->cmd_vmo) (void)sys_handle_close(c->cmd_vmo);
    if (is_owner && c->ctx_id && g_gpu_handle) {
        NevaGpuCtxDestroyV1 destroy = {
            .magic = NEVA_GPU_CTX_DESTROY_MAGIC,
            .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
            .size = sizeof(destroy),
            .ctx_id = c->ctx_id,
        };
        (void)silt_sys_service_call(
            g_gpu_handle, GPU_DRIVER_RPC_CTX_DESTROY,
            (uint64_t)(uintptr_t)&destroy, 0, 0, sizeof(destroy),
            NEVA_DEADLINE_INFINITE);
    }
    free(c);
}

long silt_sys_drm_mmap(SiltSysDesc* d, void* addr, size_t len, int prot,
                       int flags, off_t offset) {
    if (offset < 0) return -EINVAL;
    uint32_t bo_handle = (uint32_t)((uint64_t)offset >> 32);
    uint64_t bo_off = (uint64_t)offset & 0xFFFFFFFFULL;
    if ((bo_off & (USER_PAGE_SIZE - 1U)) != 0ULL) return -EINVAL;

    VmProt vprot = VM_PROT_NONE;
    if (prot & PROT_READ) vprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vprot |= (VM_PROT_READ | VM_PROT_WRITE);
    uint32_t fixed_flag = (flags & MAP_FIXED_NOREPLACE) ? VM_MAP_FIXED_NOREPLACE : 0U;
    size_t aligned = drm_page_align(len);
    if ((flags & MAP_FIXED) != 0 && addr != NULL) {
        (void)sys_munmap(addr, aligned);
        fixed_flag = VM_MAP_FIXED_NOREPLACE;
    }

    silt_sys_lock(&g_drm_lock);
    SiltDrmClient* c = get_drm_client(d);
    if (!c) {
        silt_sys_unlock(&g_drm_lock);
        return -EBADF;
    }
    SiltDrmBo* bo = find_bo_locked(c, bo_handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -EINVAL;
    }
    int rc = ensure_bo_vmo_locked(bo);
    uint32_t vmo = bo->vmo;
    silt_sys_unlock(&g_drm_lock);
    if (rc < 0) return rc;

    int64_t mapped = sys_mmap_raw(
        addr, aligned, vprot, VM_MAP_SHARED | VM_MAP_DONTFORK | fixed_flag,
        vmo, bo_off);
    if (mapped < (int64_t)USER_MMAP_BASE) return -ENOMEM;
    return (long)mapped;
}

static void copy_drm_string(char* dst, size_t* dst_len, const char* src) {
    size_t actual = strlen(src);
    if (dst && *dst_len > 0U) {
        size_t n = *dst_len < actual ? *dst_len : actual;
        memcpy(dst, src, n);
    }
    *dst_len = actual;
}

static long ioctl_version(void* user_arg, size_t user_size) {
    SiltDrmVersion v = { 0 };
    size_t sz = user_size < sizeof(v) ? user_size : sizeof(v);
    memcpy(&v, user_arg, sz);
    v.version_major = 0;
    v.version_minor = 0;
    v.version_patchlevel = 0;
    copy_drm_string(v.name, &v.name_len, "virtio_gpu");
    copy_drm_string(v.date, &v.date_len, "0");
    copy_drm_string(v.desc, &v.desc_len, "virtio GPU");
    memcpy(user_arg, &v, sz);
    return 0;
}

static long ioctl_get_cap(void* user_arg, size_t user_size) {
    SiltDrmGetCap cap = { 0 };
    size_t sz = user_size < sizeof(cap) ? user_size : sizeof(cap);
    memcpy(&cap, user_arg, sz);
    switch (cap.capability) {
        case DRM_CAP_DUMB_BUFFER_ID:
            cap.value = 1ULL;
            break;
        case DRM_CAP_PRIME_ID:
            cap.value = DRM_PRIME_CAP_IMPORT_BIT | DRM_PRIME_CAP_EXPORT_BIT;
            break;
        case DRM_CAP_TIMESTAMP_MONOTONIC_ID:
            cap.value = 1ULL;
            break;
        default:
            cap.value = 0ULL;
            break;
    }
    memcpy(user_arg, &cap, sz);
    return 0;
}

static long ioctl_gem_close(SiltDrmClient* c, const void* user_arg,
                            size_t user_size) {
    SiltDrmGemClose req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    silt_sys_lock(&g_drm_lock);
    SiltDrmBo* bo = find_bo_locked(c, req.handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -EINVAL;
    }
    if (bo->refcount > 1U) {
        bo->refcount--;
        silt_sys_unlock(&g_drm_lock);
        return 0;
    }
    SiltDrmBo snapshot = *bo;
    uint32_t ctx_id = c->ctx_id;
    memset(bo, 0, sizeof(*bo));
    silt_sys_unlock(&g_drm_lock);

    release_bo_resources(&snapshot, ctx_id, 1);
    return 0;
}

static long ioctl_prime_handle_to_fd(SiltDrmClient* c, void* user_arg,
                                     size_t user_size) {
    SiltDrmPrimeHandle req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;

    silt_sys_lock(&g_drm_lock);
    SiltDrmBo* bo = find_bo_locked(c, req.handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -EINVAL;
    }
    int rc = ensure_bo_vmo_locked(bo);
    if (rc < 0) {
        silt_sys_unlock(&g_drm_lock);
        return rc;
    }
    uint32_t dup_vmo = sys_handle_dup(
        bo->vmo, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT);
    uint32_t res_id = bo->res_id;
    uint32_t bo_size = bo->size;
    uint32_t bo_stride = bo->stride;
    uint32_t ctx_id = c->ctx_id;
    silt_sys_unlock(&g_drm_lock);
    if (!dup_vmo) return -ENOMEM;

    int d = silt_sys_desc_alloc(SILT_SYS_DRM_PRIME, dup_vmo,
                                HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                                    | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER
                                    | HANDLE_RIGHT_INSPECT,
                                O_RDWR, NULL);
    if (d < 0) {
        (void)sys_handle_close(dup_vmo);
        return d;
    }
    g_silt_sys_descs[d].aux_handle = res_id;
    g_silt_sys_descs[d].aux_value = bo_size;
    g_silt_sys_descs[d].cached_size = bo_stride;
    g_silt_sys_descs[d].cached_change_gen = ctx_id;

    int fd_flags = (req.flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) {
        silt_sys_desc_release(d);
        return fd;
    }
    silt_sys_fd_sync_cloexec(d);
    req.fd = fd;
    memcpy(user_arg, &req, sz);
    return 0;
}

static long ioctl_prime_fd_to_handle(SiltDrmClient* c, void* user_arg,
                                     size_t user_size) {
    SiltDrmPrimeHandle req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    int pd_idx = -1;
    SiltSysDesc* pd = silt_sys_fd_acquire(req.fd, &pd_idx, NULL);
    if (!pd || pd->kind != SILT_SYS_DRM_PRIME || !pd->handle) {
        if (pd) silt_sys_fd_release(pd_idx);
        return -EINVAL;
    }

    uint32_t res_id = pd->aux_handle;
    uint32_t bo_size = (uint32_t)pd->aux_value;
    uint32_t bo_stride = (uint32_t)pd->cached_size;
    uint32_t dup_vmo = sys_handle_dup(
        pd->handle, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    silt_sys_fd_release(pd_idx);
    if (!dup_vmo) return -ENOMEM;
    (void)sys_handle_set_flags(dup_vmo, HANDLE_FLAG_CLOEXEC);

    silt_sys_lock(&g_drm_lock);
    for (uint32_t i = 0; i < SILT_DRM_MAX_BOS; i++) {
        if (c->bos[i].in_use && c->bos[i].res_id == res_id) {
            c->bos[i].refcount++;
            req.handle = c->bos[i].handle;
            silt_sys_unlock(&g_drm_lock);
            (void)sys_handle_close(dup_vmo);
            memcpy(user_arg, &req, sz);
            return 0;
        }
    }
    int slot = -1;
    for (uint32_t i = 0; i < SILT_DRM_MAX_BOS; i++) {
        if (!c->bos[i].in_use) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        silt_sys_unlock(&g_drm_lock);
        (void)sys_handle_close(dup_vmo);
        return -ENOMEM;
    }
    size_t map_sz = drm_page_align(bo_size ? bo_size : USER_PAGE_SIZE);
    int64_t mapped = sys_mmap_raw(
        NULL, map_sz, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_DONTFORK, dup_vmo, 0ULL);
    if (mapped < (int64_t)USER_MMAP_BASE) {
        silt_sys_unlock(&g_drm_lock);
        (void)sys_handle_close(dup_vmo);
        return -ENOMEM;
    }
    uint32_t handle = (uint32_t)(slot + 1);
    c->bos[slot] = (SiltDrmBo){
        .in_use = 1U,
        .imported = 1U,
        .refcount = 1U,
        .handle = handle,
        .res_id = res_id,
        .size = bo_size,
        .stride = bo_stride,
        .vmo = dup_vmo,
        .cpu_map = (uint8_t*)(uintptr_t)mapped,
    };
    silt_sys_unlock(&g_drm_lock);

    req.handle = handle;
    memcpy(user_arg, &req, sz);
    return 0;
}

static long ioctl_virtgpu_getparam(const void* user_arg, size_t user_size) {
    SiltVirtgpuGetparam req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);
    if (!req.value) return -EFAULT;

    uint64_t val = 0ULL;
    switch (req.param) {
        case VIRTGPU_PARAM_3D_FEATURES_ID:
            val = g_gpu_info.virgl_3d ? 1ULL : 0ULL;
            break;
        case VIRTGPU_PARAM_CAPSET_QUERY_FIX_ID:
            val = 1ULL;
            break;
        case VIRTGPU_PARAM_RESOURCE_BLOB_ID:
            val = (g_gpu_info.flags & NEVA_GPU_INFO_FLAG_RESOURCE_BLOB) ? 1ULL : 0ULL;
            break;
        case VIRTGPU_PARAM_HOST_VISIBLE_ID:
            val = (g_gpu_info.flags & NEVA_GPU_INFO_FLAG_HOST_VISIBLE) ? 1ULL : 0ULL;
            break;
        case VIRTGPU_PARAM_CONTEXT_INIT_ID:
            val = (g_gpu_info.flags & NEVA_GPU_INFO_FLAG_CONTEXT_INIT) ? 1ULL : 0ULL;
            break;
        case VIRTGPU_PARAM_CROSS_DEVICE_ID:
        case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME_ID:
        case VIRTGPU_PARAM_GUEST_VRAM_ID:
            val = 0ULL;
            break;
        case VIRTGPU_PARAM_SUPPORTED_CAPSETS_ID:
            val = g_gpu_info.supported_capset_mask;
            break;
        default:
            return -EINVAL;
    }
    memcpy((void*)(uintptr_t)req.value, &val, sizeof(val));
    return 0;
}

static long ioctl_virtgpu_get_caps(const void* user_arg, size_t user_size) {
    SiltVirtgpuGetCaps req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);
    if (!req.addr && req.size > 0U) return -EFAULT;

    uint32_t want = req.size;
    if (want > NEVA_GPU_CAPSET_DATA_MAX) want = NEVA_GPU_CAPSET_DATA_MAX;

    NevaGpuCapsetV1 rpc = {
        .magic = NEVA_GPU_CAPSET_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(rpc),
        .capset_id = req.cap_set_id,
        .capset_version = req.cap_set_ver,
        .data_length = want,
    };
    NevaServiceResult res = silt_sys_service_call(
        g_gpu_handle, GPU_DRIVER_RPC_GET_CAPSET,
        (uint64_t)(uintptr_t)&rpc, 0, 0, sizeof(rpc), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK) return -silt_sys_status_errno(res.status);

    if (req.size > 0U) {
        memset((void*)(uintptr_t)req.addr, 0, req.size);
        uint32_t copy_n = rpc.data_length < want ? rpc.data_length : want;
        // Disable in-cmdbuf encoded transfers and host-driven staging copies:
        // Silt BO mmaps are shadow VMOs synchronized on explicit transfer ioctls.
        if (req.cap_set_id == 2U) {
            const uint32_t virgl_cap_transfer = 1U << 17;
            const uint32_t virgl_cap_copy_transfer = 1U << 26;
            const uint32_t virgl_cap_v2_copy_both_dirs = 1U << 7;
            const size_t cap_bits_off = 392U;
            const size_t cap_bits_v2_off = 688U;
            if (copy_n >= cap_bits_off + sizeof(uint32_t)) {
                uint32_t cap_bits = 0U;
                memcpy(&cap_bits, rpc.data + cap_bits_off, sizeof(cap_bits));
                cap_bits &= ~(virgl_cap_transfer | virgl_cap_copy_transfer);
                memcpy(rpc.data + cap_bits_off, &cap_bits, sizeof(cap_bits));
            }
            if (copy_n >= cap_bits_v2_off + sizeof(uint32_t)) {
                uint32_t cap_bits_v2 = 0U;
                memcpy(&cap_bits_v2, rpc.data + cap_bits_v2_off,
                       sizeof(cap_bits_v2));
                cap_bits_v2 &= ~virgl_cap_v2_copy_both_dirs;
                memcpy(rpc.data + cap_bits_v2_off, &cap_bits_v2,
                       sizeof(cap_bits_v2));
            }
        }
        if (copy_n > 0U) memcpy((void*)(uintptr_t)req.addr, rpc.data, copy_n);
    }
    return 0;
}

static long ioctl_virtgpu_resource_create(SiltDrmClient* c, void* user_arg,
                                          size_t user_size) {
    SiltVirtgpuResourceCreate req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    int ctx_rc = ensure_drm_ctx(c, 0U);
    if (ctx_rc < 0) return ctx_rc;

    silt_sys_lock(&g_drm_lock);
    int slot = -1;
    for (uint32_t i = 0; i < SILT_DRM_MAX_BOS; i++) {
        if (!c->bos[i].in_use) {
            c->bos[i].in_use = 1U;
            slot = (int)i;
            break;
        }
    }
    uint32_t ctx_id = c->ctx_id;
    silt_sys_unlock(&g_drm_lock);
    if (slot < 0) return -ENOMEM;

    NevaGpuResourceCreate3DV1 rpc = {
        .magic = NEVA_GPU_RES_CREATE_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(rpc),
        .ctx_id = ctx_id,
        .target = req.target,
        .format = req.format,
        .bind = req.bind,
        .width = req.width,
        .height = req.height,
        .depth = req.depth,
        .array_size = req.array_size,
        .last_level = req.last_level,
        .nr_samples = req.nr_samples,
        .flags = req.flags,
        .byte_size = req.size,
    };
    NevaServiceResult res = silt_sys_service_call(
        g_gpu_handle, GPU_DRIVER_RPC_RESOURCE_CREATE_3D,
        (uint64_t)(uintptr_t)&rpc, 0, 0, sizeof(rpc), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK) {
        silt_sys_lock(&g_drm_lock);
        c->bos[slot] = (SiltDrmBo){ 0 };
        silt_sys_unlock(&g_drm_lock);
        return -silt_sys_status_errno(res.status);
    }

    uint32_t bo_handle = (uint32_t)(slot + 1);
    silt_sys_lock(&g_drm_lock);
    c->bos[slot] = (SiltDrmBo){
        .in_use = 1U,
        .refcount = 1U,
        .handle = bo_handle,
        .res_id = rpc.res_id,
        .target = req.target,
        .size = rpc.allocated_bytes,
        .stride = rpc.stride,
    };
    silt_sys_unlock(&g_drm_lock);

    req.bo_handle = bo_handle;
    req.res_handle = rpc.res_id;
    req.size = rpc.allocated_bytes;
    req.stride = rpc.stride;
    memcpy(user_arg, &req, sz);
    return 0;
}

static long ioctl_virtgpu_resource_info(SiltDrmClient* c, void* user_arg,
                                        size_t user_size) {
    SiltVirtgpuResourceInfo req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    silt_sys_lock(&g_drm_lock);
    SiltDrmBo* bo = find_bo_locked(c, req.bo_handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -ENOENT;
    }
    req.res_handle = bo->res_id;
    req.size = bo->size;
    req.blob_mem = bo->blob_mem;
    silt_sys_unlock(&g_drm_lock);

    memcpy(user_arg, &req, sz);
    return 0;
}

static long ioctl_virtgpu_map(SiltDrmClient* c, void* user_arg,
                              size_t user_size) {
    SiltVirtgpuMap req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    silt_sys_lock(&g_drm_lock);
    SiltDrmBo* bo = find_bo_locked(c, req.handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -ENOENT;
    }
    int rc = ensure_bo_vmo_locked(bo);
    silt_sys_unlock(&g_drm_lock);
    if (rc < 0) return rc;

    req.offset = ((uint64_t)req.handle << 32);
    memcpy(user_arg, &req, sz);
    return 0;
}

static long ioctl_virtgpu_transfer(SiltDrmClient* c, const void* user_arg,
                                   size_t user_size, int from_host) {
    SiltVirtgpuTransfer3D req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    int ctx_rc = ensure_drm_ctx(c, 0U);
    if (ctx_rc < 0) return ctx_rc;

    silt_sys_lock(&g_drm_lock);
    SiltDrmBo* bo = find_bo_locked(c, req.bo_handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -ENOENT;
    }
    if (from_host && !bo->vmo) {
        int rc = ensure_bo_vmo_locked(bo);
        if (rc < 0) {
            silt_sys_unlock(&g_drm_lock);
            return rc;
        }
    }
    uint32_t ctx_id = c->ctx_id;
    uint32_t res_id = bo->res_id;
    uint32_t bo_size = bo->size;
    uint32_t bo_target = bo->target;
    uint32_t bo_vmo = bo->vmo;
    uint8_t* bo_map = bo->cpu_map;
    uint8_t* cmd_map = c->cmd_map;
    uint32_t cmd_bytes = c->cmd_bytes;

    uint32_t data_offset = 0U;
    uint32_t data_length = 0U;
    uint32_t xfer_flags = 0U;
    uint32_t xfer_handle = NEVA_INVALID_HANDLE;

    if (bo_vmo != NEVA_INVALID_HANDLE && bo_map != NULL && bo_size > 0U) {
        if (bo_target == 0U && req.box.h <= 1U && req.box.d <= 1U
            && req.stride == 0U) {
            data_offset = req.offset < bo_size ? req.offset : 0U;
            uint32_t avail = bo_size - data_offset;
            data_length = (req.box.w > 0U && req.box.w < avail)
                ? req.box.w : avail;
        } else {
            data_offset = 0U;
            data_length = bo_size;
        }
        if (data_length > cmd_bytes) {
            xfer_handle = sys_handle_dup(
                bo_vmo,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
            if (!xfer_handle) {
                silt_sys_unlock(&g_drm_lock);
                return -ENOMEM;
            }
            xfer_flags = NEVA_GPU_XFER_FLAG_USE_VMO_HANDLE;
        } else if (!from_host && data_length > 0U) {
            memcpy(cmd_map, bo_map + data_offset, data_length);
        }
    }

    NevaGpuTransfer3DV1 rpc = {
        .magic = NEVA_GPU_TRANSFER_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(rpc),
        .ctx_id = ctx_id,
        .res_id = res_id,
        .x = req.box.x,
        .y = req.box.y,
        .z = req.box.z,
        .width = req.box.w,
        .height = req.box.h,
        .depth = req.box.d,
        .level = req.level,
        .stride = req.stride,
        .layer_stride = req.layer_stride,
        .data_offset = data_offset,
        .offset = req.offset,
        .data_length = data_length,
        .flags = xfer_flags,
    };
    uint32_t method = from_host ? GPU_DRIVER_RPC_TRANSFER_FROM_HOST_3D
                                : GPU_DRIVER_RPC_TRANSFER_TO_HOST_3D;
    NevaServiceResult res = silt_sys_service_call(
        g_gpu_handle, method, (uint64_t)(uintptr_t)&rpc, 0,
        xfer_handle, sizeof(rpc), NEVA_DEADLINE_INFINITE);
    if (xfer_handle) (void)sys_handle_close(xfer_handle);

    if (res.status == NEVA_STATUS_OK && from_host && data_length > 0U
        && xfer_flags == 0U && bo_map != NULL) {
        memcpy(bo_map + data_offset, cmd_map, data_length);
    }
    silt_sys_unlock(&g_drm_lock);

    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

static long ioctl_virtgpu_context_init(SiltDrmClient* c, const void* user_arg,
                                       size_t user_size) {
    SiltVirtgpuContextInit req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    if (req.num_params > 16U) return -EINVAL;
    if (req.num_params > 0U && !req.ctx_set_params) return -EFAULT;

    uint32_t context_init = 0U;
    const SiltVirtgpuContextSetParam* params =
        (const SiltVirtgpuContextSetParam*)(uintptr_t)req.ctx_set_params;
    for (uint32_t i = 0; i < req.num_params; i++) {
        SiltVirtgpuContextSetParam p = params[i];
        switch (p.param) {
            case VIRTGPU_CONTEXT_PARAM_CAPSET_ID_VAL:
                if (p.value > VIRTGPU_CONTEXT_INIT_CAPSET_ID_MASK) {
                    return -EINVAL;
                }
                context_init = (uint32_t)p.value
                             & VIRTGPU_CONTEXT_INIT_CAPSET_ID_MASK;
                break;
            case VIRTGPU_CONTEXT_PARAM_NUM_RINGS_VAL:
                if (p.value == 0ULL || p.value > 64ULL) return -EINVAL;
                break;
            case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK_VAL:
            case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME_VAL:
                break;
            default:
                return -EINVAL;
        }
    }

    silt_sys_lock(&g_drm_lock);
    int already = (c->ctx_id != 0U);
    silt_sys_unlock(&g_drm_lock);
    if (already) return -EINVAL;

    return ensure_drm_ctx(c, context_init);
}

static long ioctl_virtgpu_resource_create_blob(SiltDrmClient* c, void* user_arg,
                                               size_t user_size) {
    SiltVirtgpuResourceCreateBlob req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    if (req.size == 0ULL || req.size > UINT32_MAX || req.blob_mem == 0U) {
        return -EINVAL;
    }

    int ctx_rc = ensure_drm_ctx(c, 0U);
    if (ctx_rc < 0) return ctx_rc;

    if (req.cmd_size > 0U) {
        if ((req.cmd_size & 3U) != 0U || !req.cmd) return -EINVAL;
        silt_sys_lock(&g_drm_lock);
        if (!c->in_use || !c->cmd_map || req.cmd_size > c->cmd_bytes) {
            silt_sys_unlock(&g_drm_lock);
            return -EINVAL;
        }
        memcpy(c->cmd_map, (const void*)(uintptr_t)req.cmd, req.cmd_size);
        NevaGpuSubmit3DV1 cmd_rpc = {
            .magic = NEVA_GPU_SUBMIT_MAGIC,
            .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
            .size = sizeof(cmd_rpc),
            .ctx_id = c->ctx_id,
            .cmd_offset = 0U,
            .cmd_bytes = req.cmd_size,
        };
        NevaServiceResult cmd_res = silt_sys_service_call(
            g_gpu_handle, GPU_DRIVER_RPC_SUBMIT_3D,
            (uint64_t)(uintptr_t)&cmd_rpc, 0, 0, sizeof(cmd_rpc),
            NEVA_DEADLINE_INFINITE);
        silt_sys_unlock(&g_drm_lock);
        if (cmd_res.status != NEVA_STATUS_OK) {
            return -silt_sys_status_errno(cmd_res.status);
        }
    }

    silt_sys_lock(&g_drm_lock);
    int slot = -1;
    for (uint32_t i = 0; i < SILT_DRM_MAX_BOS; i++) {
        if (!c->bos[i].in_use) {
            c->bos[i].in_use = 1U;
            slot = (int)i;
            break;
        }
    }
    uint32_t ctx_id = c->ctx_id;
    silt_sys_unlock(&g_drm_lock);
    if (slot < 0) return -ENOMEM;

    NevaGpuResourceCreateBlobV1 rpc = {
        .magic = NEVA_GPU_BLOB_CREATE_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(rpc),
        .ctx_id = ctx_id,
        .blob_mem = req.blob_mem,
        .blob_flags = req.blob_flags,
        .blob_id = req.blob_id,
        .byte_size = req.size,
    };
    NevaServiceResult res = silt_sys_service_call(
        g_gpu_handle, GPU_DRIVER_RPC_RESOURCE_CREATE_BLOB,
        (uint64_t)(uintptr_t)&rpc, 0, 0, sizeof(rpc), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK || rpc.res_id == 0U) {
        if (res.handle) (void)sys_handle_close(res.handle);
        silt_sys_lock(&g_drm_lock);
        c->bos[slot] = (SiltDrmBo){ 0 };
        silt_sys_unlock(&g_drm_lock);
        return -silt_sys_status_errno(res.status);
    }

    uint32_t alloc_bytes = rpc.allocated_bytes ? rpc.allocated_bytes
                                               : (uint32_t)req.size;
    uint32_t bo_vmo = res.handle;
    if (bo_vmo != NEVA_INVALID_HANDLE) {
        (void)sys_handle_set_flags(bo_vmo, HANDLE_FLAG_CLOEXEC);
    }

    uint32_t bo_handle = (uint32_t)(slot + 1);
    silt_sys_lock(&g_drm_lock);
    c->bos[slot] = (SiltDrmBo){
        .in_use = 1U,
        .is_blob = 1U,
        .refcount = 1U,
        .handle = bo_handle,
        .res_id = rpc.res_id,
        .size = alloc_bytes,
        .blob_mem = req.blob_mem,
        .vmo = bo_vmo,
        .cpu_map = NULL,
    };
    silt_sys_unlock(&g_drm_lock);

    req.bo_handle = bo_handle;
    req.res_handle = rpc.res_id;
    memcpy(user_arg, &req, sz);
    return 0;
}

static long ioctl_virtgpu_execbuffer(SiltDrmClient* c, void* user_arg,
                                     size_t user_size) {
    SiltVirtgpuExecbuffer req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    if ((req.flags & VIRTGPU_EXECBUF_FENCE_FD_IN_BIT) != 0U) {
        return -EINVAL;
    }
    if (req.size > 0U) {
        if ((req.size & 3U) != 0U || !req.command) return -EINVAL;

        int ctx_rc = ensure_drm_ctx(c, 0U);
        if (ctx_rc < 0) return ctx_rc;

        silt_sys_lock(&g_drm_lock);
        if (!c->in_use || !c->cmd_map || req.size > c->cmd_bytes) {
            silt_sys_unlock(&g_drm_lock);
            return -EINVAL;
        }
        memcpy(c->cmd_map, (const void*)(uintptr_t)req.command, req.size);
        uint32_t rpc_flags = 0U;
        if ((req.flags & VIRTGPU_EXECBUF_RING_IDX_BIT) != 0U) {
            rpc_flags = NEVA_GPU_SUBMIT_FLAG_RING_IDX
                      | ((req.ring_idx & NEVA_GPU_SUBMIT_RING_IDX_MASK)
                         << NEVA_GPU_SUBMIT_RING_IDX_SHIFT);
        }
        NevaGpuSubmit3DV1 rpc = {
            .magic = NEVA_GPU_SUBMIT_MAGIC,
            .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
            .size = sizeof(rpc),
            .ctx_id = c->ctx_id,
            .cmd_offset = 0U,
            .cmd_bytes = req.size,
            .flags = rpc_flags,
        };
        NevaServiceResult res = silt_sys_service_call(
            g_gpu_handle, GPU_DRIVER_RPC_SUBMIT_3D,
            (uint64_t)(uintptr_t)&rpc, 0, 0, sizeof(rpc), NEVA_DEADLINE_INFINITE);
        silt_sys_unlock(&g_drm_lock);
        if (res.status != NEVA_STATUS_OK) {
            return -silt_sys_status_errno(res.status);
        }
    }

    if ((req.flags & VIRTGPU_EXECBUF_FENCE_FD_OUT_BIT) != 0U) {
        long ffd = silt_sys_eventfd2(1U, EFD_CLOEXEC);
        if (ffd < 0) return ffd;
        req.fence_fd = (int32_t)ffd;
        memcpy(user_arg, &req, sz);
    }
    return 0;
}

static long ioctl_virtgpu_wait(SiltDrmClient* c, const void* user_arg,
                               size_t user_size) {
    SiltVirtgpuWait req = { 0 };
    size_t sz = user_size < sizeof(req) ? user_size : sizeof(req);
    memcpy(&req, user_arg, sz);

    silt_sys_lock(&g_drm_lock);
    SiltDrmBo* bo = find_bo_locked(c, req.handle);
    if (!bo) {
        silt_sys_unlock(&g_drm_lock);
        return -ENOENT;
    }
    NevaGpuWaitV1 rpc = {
        .magic = NEVA_GPU_WAIT_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(rpc),
        .ctx_id = c->ctx_id,
        .res_id = bo->res_id,
        .flags = (req.flags & 1U) ? NEVA_GPU_WAIT_FLAG_NONBLOCK : 0U,
    };
    silt_sys_unlock(&g_drm_lock);

    NevaServiceResult res = silt_sys_service_call(
        g_gpu_handle, GPU_DRIVER_RPC_WAIT,
        (uint64_t)(uintptr_t)&rpc, 0, 0, sizeof(rpc), NEVA_DEADLINE_INFINITE);
    return res.status == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(res.status);
}

long silt_sys_drm_ioctl(SiltSysDesc* d, unsigned long req, long arg) {
    if (DRM_IOC_TYPE(req) != DRM_IOCTL_BASE_TYPE) return -ENOTTY;
    SiltDrmClient* c = get_drm_client(d);
    if (!c) return -EBADF;

    void* user_arg = (void*)(uintptr_t)arg;
    size_t user_size = (size_t)DRM_IOC_SIZE(req);
    if (user_size > 0U && !user_arg) return -EFAULT;

    switch (DRM_IOC_NR(req)) {
        case DRM_NR_VERSION:
            return ioctl_version(user_arg, user_size);
        case DRM_NR_GET_CAP:
            return ioctl_get_cap(user_arg, user_size);
        case DRM_NR_GEM_CLOSE:
            return ioctl_gem_close(c, user_arg, user_size);
        case DRM_NR_PRIME_HANDLE_TO_FD:
            return ioctl_prime_handle_to_fd(c, user_arg, user_size);
        case DRM_NR_PRIME_FD_TO_HANDLE:
            return ioctl_prime_fd_to_handle(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_GETPARAM:
            return ioctl_virtgpu_getparam(user_arg, user_size);
        case DRM_NR_VIRTGPU_GET_CAPS:
            return ioctl_virtgpu_get_caps(user_arg, user_size);
        case DRM_NR_VIRTGPU_RESOURCE_CREATE:
            return ioctl_virtgpu_resource_create(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_RESOURCE_INFO:
            return ioctl_virtgpu_resource_info(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_MAP:
            return ioctl_virtgpu_map(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_TRANSFER_TO:
            return ioctl_virtgpu_transfer(c, user_arg, user_size, 0);
        case DRM_NR_VIRTGPU_TRANSFER_FROM:
            return ioctl_virtgpu_transfer(c, user_arg, user_size, 1);
        case DRM_NR_VIRTGPU_EXECBUFFER:
            return ioctl_virtgpu_execbuffer(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_WAIT:
            return ioctl_virtgpu_wait(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_CREATE_BLOB:
            return ioctl_virtgpu_resource_create_blob(c, user_arg, user_size);
        case DRM_NR_VIRTGPU_CONTEXT_INIT:
            return ioctl_virtgpu_context_init(c, user_arg, user_size);
        default:
            return -EINVAL;
    }
}
