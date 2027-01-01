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

#define ANON_POOL_MAX_CHUNKS  48U
#define ANON_POOL_MAX_PAGES   128U
#define ANON_REGION_MAX       256U

typedef struct {
    int in_use;
    uintptr_t base;
    size_t npages;
    uint64_t used_bits[2];
    uint64_t dirty_bits[2];
    uint64_t prot_dirty_bits[2];
    uint64_t external_bits[2];
    uint64_t file_backed_bits[2];
    uint8_t page_prot[ANON_POOL_MAX_PAGES];
} SiltAnonChunk;

typedef struct {
    int in_use;
    uintptr_t base;
    size_t len;
    uint8_t prot;
} SiltAnonRegion;

static SiltAnonChunk g_anon_pool[ANON_POOL_MAX_CHUNKS];
static SiltAnonRegion g_anon_regions[ANON_REGION_MAX];
static SiltSysLock g_anon_pool_lock;
static size_t g_silt_mapped_pages;
static uintptr_t g_brk_floor;
static uintptr_t g_brk_cur;

#define SILT_FILE_SHM_MAX 64U

typedef struct {
    int in_use;
    uint64_t volume_id;
    uint64_t object_id;
    uint32_t object_generation;
    uint32_t vmo_handle;
    size_t capacity_bytes;
} SiltFileSharedVmo;

static SiltFileSharedVmo g_file_shared_vmos[SILT_FILE_SHM_MAX];
static SiltSysLock g_file_shared_lock;

long silt_sys_mem_estimated_pages(void) {
    silt_sys_lock(&g_anon_pool_lock);
    size_t pages = g_silt_mapped_pages;
    silt_sys_unlock(&g_anon_pool_lock);
    if (pages < 4096U) pages = 4096U;
    return (long)pages;
}

void silt_sys_mem_reset_locks_in_child(void) {
    silt_sys_lock_reset(&g_anon_pool_lock);
    silt_sys_lock_reset(&g_file_shared_lock);
}

void silt_sys_file_shared_invalidate(uint64_t volume_id, uint64_t object_id) {
    uint32_t to_close[SILT_FILE_SHM_MAX];
    size_t n = 0;
    silt_sys_lock(&g_file_shared_lock);
    for (uint32_t i = 0; i < SILT_FILE_SHM_MAX; i++) {
        SiltFileSharedVmo* e = &g_file_shared_vmos[i];
        if (!e->in_use) continue;
        if (e->volume_id == volume_id && e->object_id == object_id) {
            if (e->vmo_handle) to_close[n++] = e->vmo_handle;
            *e = (SiltFileSharedVmo){ 0 };
        }
    }
    silt_sys_unlock(&g_file_shared_lock);
    for (size_t i = 0; i < n; i++) {
        (void)sys_handle_close(to_close[i]);
    }
}

static int pool_bit_get(const uint64_t bits[2], size_t idx) {
    return (int)((bits[idx >> 6] >> (idx & 63U)) & 1ULL);
}

static void pool_bit_set(uint64_t bits[2], size_t idx, int val) {
    uint64_t mask = 1ULL << (idx & 63U);
    if (val) bits[idx >> 6] |= mask;
    else bits[idx >> 6] &= ~mask;
}

static void anon_region_remove_locked(uintptr_t uaddr, size_t aligned) {
    if (aligned == 0 || aligned > UINTPTR_MAX - uaddr) return;
    uintptr_t uend = uaddr + aligned;
    for (uint32_t i = 0; i < ANON_REGION_MAX; i++) {
        SiltAnonRegion* r = &g_anon_regions[i];
        if (!r->in_use) continue;
        uintptr_t rend = r->base + r->len;
        if (uend <= r->base || uaddr >= rend) continue;
        if (uaddr <= r->base && uend >= rend) {
            *r = (SiltAnonRegion){ 0 };
        } else if (uaddr <= r->base) {
            r->base = uend;
            r->len = rend - uend;
        } else if (uend >= rend) {
            r->len = uaddr - r->base;
        } else {
            uint8_t saved_prot = r->prot;
            r->len = uaddr - r->base;
            for (uint32_t j = 0; j < ANON_REGION_MAX; j++) {
                if (!g_anon_regions[j].in_use) {
                    g_anon_regions[j] = (SiltAnonRegion){
                        .in_use = 1,
                        .base = uend,
                        .len = rend - uend,
                        .prot = saved_prot,
                    };
                    break;
                }
            }
        }
    }
}

static void anon_region_record_locked(uintptr_t base, size_t len, int prot) {
    anon_region_remove_locked(base, len);
    uint8_t p = (uint8_t)(prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
    for (uint32_t i = 0; i < ANON_REGION_MAX; i++) {
        if (!g_anon_regions[i].in_use) {
            g_anon_regions[i] = (SiltAnonRegion){
                .in_use = 1,
                .base = base,
                .len = len,
                .prot = p,
            };
            return;
        }
    }
}

static void anon_region_set_prot_locked(uintptr_t uaddr, size_t aligned, int prot) {
    if (aligned == 0 || aligned > UINTPTR_MAX - uaddr) return;
    uintptr_t uend = uaddr + aligned;
    uint8_t p = (uint8_t)(prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
    for (uint32_t i = 0; i < ANON_REGION_MAX; i++) {
        SiltAnonRegion* r = &g_anon_regions[i];
        if (!r->in_use) continue;
        uintptr_t rend = r->base + r->len;
        if (uend <= r->base || uaddr >= rend) continue;
        uintptr_t ov_start = uaddr > r->base ? uaddr : r->base;
        uintptr_t ov_end = uend < rend ? uend : rend;
        if (ov_start == r->base && ov_end == rend) {
            r->prot = p;
            continue;
        }
        uintptr_t orig_base = r->base;
        uintptr_t orig_end = rend;
        uint8_t old_prot = r->prot;
        r->base = ov_start;
        r->len = ov_end - ov_start;
        r->prot = p;
        if (orig_base < ov_start) {
            for (uint32_t j = 0; j < ANON_REGION_MAX; j++) {
                if (!g_anon_regions[j].in_use) {
                    g_anon_regions[j] = (SiltAnonRegion){
                        .in_use = 1,
                        .base = orig_base,
                        .len = ov_start - orig_base,
                        .prot = old_prot,
                    };
                    break;
                }
            }
        }
        if (ov_end < orig_end) {
            for (uint32_t j = 0; j < ANON_REGION_MAX; j++) {
                if (!g_anon_regions[j].in_use) {
                    g_anon_regions[j] = (SiltAnonRegion){
                        .in_use = 1,
                        .base = ov_end,
                        .len = orig_end - ov_end,
                        .prot = old_prot,
                    };
                    break;
                }
            }
        }
    }
}

static int find_free_run(const SiltAnonChunk* c, size_t need_pages, size_t* first_out) {
    if (c->npages < need_pages) return 0;
    uint64_t mask0 = c->npages >= 64U ? UINT64_MAX : ((1ULL << c->npages) - 1ULL);
    uint64_t free0 = ~c->used_bits[0] & mask0;
    uint64_t free1 = 0ULL;
    if (c->npages > 64U) {
        size_t hi = c->npages - 64U;
        uint64_t mask1 = hi >= 64U ? UINT64_MAX : ((1ULL << hi) - 1ULL);
        free1 = ~c->used_bits[1] & mask1;
    }
    if ((free0 | free1) == 0ULL) return 0;
    if (need_pages == 1U) {
        *first_out = free0 ? (size_t)__builtin_ctzll(free0)
                           : (64U + (size_t)__builtin_ctzll(free1));
        return 1;
    }
    size_t run = 0;
    for (size_t i = 0; i < c->npages; i++) {
        if (!pool_bit_get(c->used_bits, i)) {
            run++;
            if (run == need_pages) {
                *first_out = i + 1U - need_pages;
                return 1;
            }
        } else {
            run = 0;
        }
    }
    return 0;
}

static uintptr_t anon_pool_alloc(size_t need_pages) {
    if (need_pages == 0 || need_pages > ANON_POOL_MAX_PAGES) return 0;

    silt_sys_lock(&g_anon_pool_lock);
    size_t active_count = 0;
    for (uint32_t i = 0; i < ANON_POOL_MAX_CHUNKS; i++) {
        SiltAnonChunk* c = &g_anon_pool[i];
        if (!c->in_use) continue;
        active_count++;
        size_t first = 0;
        if (find_free_run(c, need_pages, &first)) {
            uint64_t need_zero[2] = { 0, 0 };
            for (size_t p = first; p < first + need_pages; p++) {
                pool_bit_set(c->used_bits, p, 1);
                pool_bit_set(c->file_backed_bits, p, 0);
                c->page_prot[p] = (uint8_t)(PROT_READ | PROT_WRITE);
                if (pool_bit_get(c->dirty_bits, p)) {
                    pool_bit_set(need_zero, p, 1);
                    pool_bit_set(c->dirty_bits, p, 0);
                }
            }
            uintptr_t base = c->base;
            g_silt_mapped_pages += need_pages;
            silt_sys_unlock(&g_anon_pool_lock);
            for (size_t p = first; p < first + need_pages; p++) {
                if (pool_bit_get(need_zero, p)) {
                    memset((void*)(base + p * USER_PAGE_SIZE), 0, USER_PAGE_SIZE);
                }
            }
            return base + first * USER_PAGE_SIZE;
        }
    }
    if (active_count >= ANON_POOL_MAX_CHUNKS) {
        silt_sys_unlock(&g_anon_pool_lock);
        return 0;
    }
    size_t chunk_pages = 128U;
    if (need_pages <= 16U && active_count < 2U) {
        chunk_pages = 16U;
    } else if (need_pages <= 32U && active_count < 6U) {
        chunk_pages = 32U;
    } else if (need_pages <= 64U && active_count < 12U) {
        chunk_pages = 64U;
    }
    if (chunk_pages < need_pages) chunk_pages = need_pages;
    silt_sys_unlock(&g_anon_pool_lock);

    int64_t mapped = sys_mmap_raw(
        NULL, chunk_pages * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        NEVA_INVALID_HANDLE, 0);
    if (mapped < (int64_t)USER_MMAP_BASE && chunk_pages > need_pages) {
        chunk_pages = need_pages;
        mapped = sys_mmap_raw(
            NULL, chunk_pages * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
            NEVA_INVALID_HANDLE, 0);
    }
    if (mapped < (int64_t)USER_MMAP_BASE) {
        return 0;
    }

    silt_sys_lock(&g_anon_pool_lock);
    int slot = -1;
    for (uint32_t i = 0; i < ANON_POOL_MAX_CHUNKS; i++) {
        if (!g_anon_pool[i].in_use) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        silt_sys_unlock(&g_anon_pool_lock);
        (void)sys_munmap((void*)(uintptr_t)mapped, chunk_pages * USER_PAGE_SIZE);
        return 0;
    }
    SiltAnonChunk* c = &g_anon_pool[slot];
    c->in_use = 1;
    c->base = (uintptr_t)mapped;
    c->npages = chunk_pages;
    c->used_bits[0] = 0;
    c->used_bits[1] = 0;
    c->dirty_bits[0] = 0;
    c->dirty_bits[1] = 0;
    c->prot_dirty_bits[0] = 0;
    c->prot_dirty_bits[1] = 0;
    c->external_bits[0] = 0;
    c->external_bits[1] = 0;
    c->file_backed_bits[0] = 0;
    c->file_backed_bits[1] = 0;
    for (size_t p = 0; p < chunk_pages; p++) {
        c->page_prot[p] = (uint8_t)(PROT_READ | PROT_WRITE);
    }
    for (size_t p = 0; p < need_pages; p++) {
        pool_bit_set(c->used_bits, p, 1);
    }
    g_silt_mapped_pages += need_pages;
    silt_sys_unlock(&g_anon_pool_lock);
    return (uintptr_t)mapped;
}

#define SHM_VMO_DUP_RIGHTS \
    (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC \
     | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT)

int silt_sys_shm_open_path(const char* path, int flags) {
    if (!path || strlen(path) > NEVA_FS_PATH_MAX) return -ENAMETOOLONG;
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;

    int existing = find_shm_entry(path);
    if (existing >= 0) {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
        uint32_t dup_rights = SHM_VMO_DUP_RIGHTS;
        if ((flags & O_ACCMODE) == O_RDONLY) {
            dup_rights &= ~(uint32_t)HANDLE_RIGHT_WRITE;
        }
        uint32_t dup_h = sys_handle_dup(
            g_shm_entries[existing].handle, dup_rights);
        if (!dup_h) return -ENOMEM;
        int d = silt_sys_desc_alloc(
            SILT_SYS_SHM, dup_h, dup_rights,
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

    int64_t vmo_res = sys_vmo_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, VM_OBJECT_FLAG_RESIZABLE);
    if (vmo_res <= 0) return -ENOMEM;
    uint32_t vmo = (uint32_t)vmo_res;
    uint32_t fd_h = sys_handle_dup(vmo, SHM_VMO_DUP_RIGHTS);
    if (!fd_h) { (void)sys_handle_close(vmo); return -ENOMEM; }

    g_shm_entries[slot] = (SiltSysShmEntry){
        .in_use = 1,
        .handle = vmo,
        .size_bytes = 0,
    };
    strcpy(g_shm_entries[slot].name, path);

    int d = silt_sys_desc_alloc(
        SILT_SYS_SHM, fd_h, SHM_VMO_DUP_RIGHTS,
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
    if (!d || d->kind != SILT_SYS_SHM || !d->handle || length < 0) return -EINVAL;
    size_t backing = length == 0 ? USER_PAGE_SIZE : page_align((size_t)length);
    int64_t rrc = (int64_t)sys_rpc(d->handle, VM_OBJECT_RPC_RESIZE, backing, 0);
    if (rrc != NEVA_STATUS_OK && rrc != NEVA_STATUS_BUSY) {
        return -silt_sys_status_errno((NevaStatus)rrc);
    }
    if (d->path[0]) {
        int slot = find_shm_entry(d->path);
        if (slot >= 0) {
            g_shm_entries[slot].size_bytes = (uint64_t)length;
        }
    }
    d->aux_value = (uint64_t)length;
    return 0;
}

long silt_sys_shm_io(SiltSysDesc* d, void* buf, size_t len, int writing,
                     off_t* offset_override) {
    if (!d || d->kind != SILT_SYS_SHM || !d->handle) return -EBADF;
    uint64_t offset = offset_override ? (uint64_t)*offset_override : d->offset;
    if (!writing && offset >= d->aux_value) {
        NevaVmObjectInfoV1 vinfo = { 0 };
        if ((int64_t)sys_rpc(d->handle, VM_OBJECT_RPC_QUERY,
                             (uint64_t)(uintptr_t)&vinfo,
                             sizeof(vinfo)) == NEVA_STATUS_OK
            && vinfo.size_bytes > d->aux_value) {
            d->aux_value = vinfo.size_bytes;
        }
    }
    if (!writing && offset >= d->aux_value) return 0;
    if (!writing && len > d->aux_value - offset) len = (size_t)(d->aux_value - offset);
    if (len == 0) return 0;

    if (writing && offset + len > d->aux_value) {
        long frc = silt_sys_shm_ftruncate(d, (off_t)(offset + len));
        if (frc < 0) return frc;
    }

    // Map only the page-aligned window covering [offset, offset+len) (SILT-H15).
    uint64_t page_off = offset & ~(uint64_t)(USER_PAGE_SIZE - 1U);
    size_t intra = (size_t)(offset - page_off);
    size_t span = page_align(intra + len);
    VmProt prot = writing ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
    int64_t mapped = sys_mmap_raw(
        NULL, span, prot, VM_MAP_SHARED | VM_MAP_DONTFORK, d->handle, page_off);
    if (mapped < (int64_t)USER_MMAP_BASE) return -ENOMEM;

    if (writing) {
        memcpy((uint8_t*)(uintptr_t)mapped + intra, buf, len);
    } else {
        memcpy(buf, (const uint8_t*)(uintptr_t)mapped + intra, len);
    }
    (void)sys_munmap((void*)(uintptr_t)mapped, span);
    if (!offset_override) d->offset = offset + len;
    return (long)len;
}

long silt_sys_memfd_create(const char* name, unsigned int flags) {
    (void)name;
    if ((flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | 0x0008U | 0x0010U)) != 0) {
        return -EINVAL;
    }
    if (silt_sys_fd_capacity(1) < 0) return -EMFILE;
    int64_t vmo_res = sys_vmo_create_anonymous(
        USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, VM_OBJECT_FLAG_RESIZABLE);
    if (vmo_res <= 0) return -ENOMEM;
    uint32_t vmo = (uint32_t)vmo_res;
    uint16_t init_seals = 0;
    if ((flags & MFD_ALLOW_SEALING) == 0U) {
        // Match Linux memfd_create: disallow future sealing unless MFD_ALLOW_SEALING.
        int64_t seal_rc = (int64_t)sys_rpc(
            vmo, VM_OBJECT_RPC_SEAL, VM_OBJECT_SEAL_SEAL, 0);
        if (seal_rc >= 0) init_seals = 0x01U;
    }
    int d = silt_sys_desc_alloc(
        SILT_SYS_SHM, vmo, SHM_VMO_DUP_RIGHTS, O_RDWR, NULL);
    if (d < 0) { (void)sys_handle_close(vmo); return d; }
    g_silt_sys_descs[d].aux_value = 0;
    g_silt_sys_descs[d].shm_seals = init_seals;
    int fd = silt_sys_fd_alloc_from(d, 0, (flags & MFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

static SiltFileSharedVmo* find_file_shared_locked(uint64_t volume_id,
                                                  uint64_t object_id,
                                                  uint32_t gen) {
    for (uint32_t i = 0; i < SILT_FILE_SHM_MAX; i++) {
        SiltFileSharedVmo* e = &g_file_shared_vmos[i];
        if (e->in_use && e->volume_id == volume_id
            && e->object_id == object_id && e->object_generation == gen) {
            return e;
        }
    }
    return NULL;
}

static int64_t mmap_raw_with_fixed(void* addr, size_t aligned, VmProt vprot,
                                   uint32_t base_flags, uint32_t handle,
                                   uint64_t offset, int linux_flags) {
    uint32_t fflag = 0;
    if ((linux_flags & MAP_FIXED_NOREPLACE) != 0) {
        fflag = VM_MAP_FIXED_NOREPLACE;
    } else if ((linux_flags & MAP_FIXED) != 0) {
        fflag = SILT_VM_MAP_FIXED;
    }
    int64_t mapped = sys_mmap_raw(
        addr, aligned, vprot, base_flags | fflag, handle, offset);
    if (mapped == NEVA_STATUS_INVALID_ARGUMENT
        && fflag == SILT_VM_MAP_FIXED) {
        // Fallback for kernels that have not yet merged atomic VM_MAP_FIXED.
        (void)sys_munmap(addr, aligned);
        mapped = sys_mmap_raw(
            addr, aligned, vprot, base_flags | VM_MAP_FIXED_NOREPLACE,
            handle, offset);
    }
    return mapped;
}

static long mmap_file_pager(uint32_t file_handle, void* addr, size_t aligned,
                            VmProt vprot, uint32_t sharing, int linux_flags,
                            off_t offset) {
    NevaServiceResult pager = silt_sys_service_call(
        file_handle, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (pager.status != NEVA_STATUS_OK || !pager.handle) {
        if (pager.handle) (void)sys_handle_close(pager.handle);
        return -ENOSYS;
    }
    NevaServiceResult vmo = silt_sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(pager.handle);
    if (vmo.status != NEVA_STATUS_OK || !vmo.handle) {
        if (vmo.handle) (void)sys_handle_close(vmo.handle);
        return -ENOSYS;
    }
    int64_t mapped = mmap_raw_with_fixed(
        addr, aligned, vprot, sharing | VM_MAP_INHERIT,
        vmo.handle, (uint64_t)offset, linux_flags);
    (void)sys_handle_close(vmo.handle);
    if (mapped >= (int64_t)USER_MMAP_BASE) return (long)mapped;
    if (mapped == NEVA_STATUS_ALREADY_EXISTS) return -EEXIST;
    if (mapped == NEVA_STATUS_ACCESS_DENIED
        || mapped == NEVA_STATUS_NOT_SUPPORTED
        || mapped == NEVA_STATUS_INVALID_ARGUMENT) {
        return -ENOSYS;
    }
    return -ENOMEM;
}

static long mmap_shared_writable_file(int fd, SiltSysDesc* d, void* addr,
                                      size_t aligned, VmProt vprot,
                                      int linux_flags, off_t offset) {
    if ((d->status_flags & O_ACCMODE) != O_RDWR) return -EACCES;
    if ((uint64_t)offset > SIZE_MAX - aligned) return -EINVAL;

    // Primary path: real kernel pager-backed VM_MAP_SHARED for cross-process
    // coherence and durable writeback via msync() (required for SQLite WAL).
    long pager_rc = mmap_file_pager(
        d->handle, addr, aligned, vprot, VM_MAP_SHARED, linux_flags, offset);
    if (pager_rc != -ENOSYS) return pager_rc;

    // Fallback for synthetic backends without pager support (e.g. /tmp).
    NevaRemoteFileInfoV1 finfo = { 0 };
    if (silt_sys_query_file(d->handle, &finfo) < 0) return -EACCES;

    size_t need_cap = page_align((size_t)offset + aligned);
    if (finfo.byte_size > need_cap && finfo.byte_size <= (64ULL << 20)) {
        need_cap = page_align((size_t)finfo.byte_size);
    }

    silt_sys_lock(&g_file_shared_lock);
    SiltFileSharedVmo* existing = find_file_shared_locked(
        finfo.volume_id, finfo.object_id, finfo.object_generation);
    if (existing) {
        if (need_cap > existing->capacity_bytes) {
            int64_t rrc = (int64_t)sys_rpc(
                existing->vmo_handle, VM_OBJECT_RPC_RESIZE, need_cap, 0);
            if (rrc == NEVA_STATUS_OK || rrc == NEVA_STATUS_BUSY) {
                existing->capacity_bytes = need_cap;
            }
        }
        uint32_t dup_vmo = sys_handle_dup(existing->vmo_handle, SHM_VMO_DUP_RIGHTS);
        silt_sys_unlock(&g_file_shared_lock);
        if (!dup_vmo) return -ENOMEM;
        int64_t mapped = mmap_raw_with_fixed(
            addr, aligned, vprot, VM_MAP_SHARED | VM_MAP_INHERIT,
            dup_vmo, (uint64_t)offset, linux_flags);
        (void)sys_handle_close(dup_vmo);
        if (mapped >= (int64_t)USER_MMAP_BASE) return (long)mapped;
        return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
    }
    silt_sys_unlock(&g_file_shared_lock);

    int64_t created = sys_vmo_create_anonymous(
        need_cap, VM_PROT_READ | VM_PROT_WRITE, VM_OBJECT_FLAG_RESIZABLE);
    if (created <= 0) return -ENOMEM;
    uint32_t vmo = (uint32_t)created;
    (void)sys_handle_set_flags(vmo, HANDLE_FLAG_CLOEXEC);

    if (finfo.byte_size > 0) {
        int64_t tmp = sys_mmap_raw(
            NULL, need_cap, VM_PROT_READ | VM_PROT_WRITE,
            VM_MAP_SHARED | VM_MAP_DONTFORK, vmo, 0);
        if (tmp >= (int64_t)USER_MMAP_BASE) {
            size_t to_read = finfo.byte_size < need_cap
                ? (size_t)finfo.byte_size : need_cap;
            size_t got = 0;
            while (got < to_read) {
                long r = silt_sys_pread64(
                    fd, (uint8_t*)(uintptr_t)tmp + got, to_read - got,
                    (off_t)got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            (void)sys_munmap((void*)(uintptr_t)tmp, need_cap);
        }
    }

    uint32_t dup_vmo = 0;
    uint32_t evicted_handle = 0;
    silt_sys_lock(&g_file_shared_lock);
    existing = find_file_shared_locked(
        finfo.volume_id, finfo.object_id, finfo.object_generation);
    if (existing) {
        if (need_cap > existing->capacity_bytes) {
            int64_t rrc = (int64_t)sys_rpc(
                existing->vmo_handle, VM_OBJECT_RPC_RESIZE, need_cap, 0);
            if (rrc == NEVA_STATUS_OK || rrc == NEVA_STATUS_BUSY) {
                existing->capacity_bytes = need_cap;
            }
        }
        dup_vmo = sys_handle_dup(existing->vmo_handle, SHM_VMO_DUP_RIGHTS);
        silt_sys_unlock(&g_file_shared_lock);
        (void)sys_handle_close(vmo);
    } else {
        int slot = -1;
        for (uint32_t i = 0; i < SILT_FILE_SHM_MAX; i++) {
            if (!g_file_shared_vmos[i].in_use) { slot = (int)i; break; }
        }
        if (slot < 0) {
            slot = 0;
            evicted_handle = g_file_shared_vmos[0].vmo_handle;
        }
        g_file_shared_vmos[slot] = (SiltFileSharedVmo){
            .in_use = 1,
            .volume_id = finfo.volume_id,
            .object_id = finfo.object_id,
            .object_generation = finfo.object_generation,
            .vmo_handle = vmo,
            .capacity_bytes = need_cap,
        };
        dup_vmo = sys_handle_dup(vmo, SHM_VMO_DUP_RIGHTS);
        silt_sys_unlock(&g_file_shared_lock);
        if (evicted_handle) (void)sys_handle_close(evicted_handle);
    }
    if (!dup_vmo) return -ENOMEM;

    int64_t mapped = mmap_raw_with_fixed(
        addr, aligned, vprot, VM_MAP_SHARED | VM_MAP_INHERIT,
        dup_vmo, (uint64_t)offset, linux_flags);
    (void)sys_handle_close(dup_vmo);
    if (mapped >= (int64_t)USER_MMAP_BASE) return (long)mapped;
    return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
}

static void anon_pool_detach_overlap(uintptr_t uaddr, size_t aligned) {
    if (aligned == 0 || aligned > UINTPTR_MAX - uaddr) return;
    uintptr_t uend = uaddr + aligned;
    silt_sys_lock(&g_anon_pool_lock);
    for (uint32_t i = 0; i < ANON_POOL_MAX_CHUNKS; i++) {
        SiltAnonChunk* c = &g_anon_pool[i];
        if (!c->in_use) continue;
        uintptr_t c_end = c->base + c->npages * USER_PAGE_SIZE;
        if (uend <= c->base || uaddr >= c_end) continue;
        uintptr_t ov_start = uaddr > c->base ? uaddr : c->base;
        uintptr_t ov_end = uend < c_end ? uend : c_end;
        size_t p_start = (ov_start - c->base) / USER_PAGE_SIZE;
        size_t p_end = (ov_end - c->base) / USER_PAGE_SIZE;
        for (size_t p = p_start; p < p_end; p++) {
            if (!pool_bit_get(c->external_bits, p)
                && pool_bit_get(c->used_bits, p)) {
                if (g_silt_mapped_pages > 0) g_silt_mapped_pages--;
            }
            pool_bit_set(c->external_bits, p, 1);
            pool_bit_set(c->used_bits, p, 1);
            pool_bit_set(c->dirty_bits, p, 0);
            pool_bit_set(c->prot_dirty_bits, p, 0);
            pool_bit_set(c->file_backed_bits, p, 0);
        }
        int all_external = 1;
        for (size_t p = 0; p < c->npages; p++) {
            if (!pool_bit_get(c->external_bits, p)) {
                all_external = 0;
                break;
            }
        }
        if (all_external) {
            *c = (SiltAnonChunk){ 0 };
        }
    }
    silt_sys_unlock(&g_anon_pool_lock);
}

static int chunk_range_clean_in_pool_locked(const SiltAnonChunk* c,
                                            size_t first, size_t count) {
    for (size_t p = first; p < first + count; p++) {
        if (pool_bit_get(c->external_bits, p)) return 0;
    }
    return 1;
}

long silt_sys_mmap(void* addr, size_t len, int prot, int flags, int fd,
                   off_t offset) {
    if (len == 0 || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    size_t aligned = page_align(len);
    VmProt vprot = VM_PROT_NONE;
    if (prot & PROT_READ) vprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vprot |= (VM_PROT_READ | VM_PROT_WRITE);
    if (prot & PROT_EXEC) vprot |= VM_PROT_EXEC;

    if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) != 0) {
        if (addr == NULL || ((uintptr_t)addr & (USER_PAGE_SIZE - 1U)) != 0) {
            return -EINVAL;
        }
    }

    if ((flags & MAP_ANONYMOUS) != 0) {
        if ((flags & MAP_FIXED) != 0 && (flags & MAP_FIXED_NOREPLACE) == 0) {
            anon_pool_detach_overlap((uintptr_t)addr, aligned);
            silt_sys_lock(&g_anon_pool_lock);
            anon_region_remove_locked((uintptr_t)addr, aligned);
            silt_sys_unlock(&g_anon_pool_lock);
        }
        if ((flags & MAP_SHARED) != 0) {
            int64_t vmo_res = sys_vmo_create_anonymous(
                aligned, VM_PROT_READ | VM_PROT_WRITE, 0);
            if (vmo_res <= 0) return -ENOMEM;
            uint32_t vmo = (uint32_t)vmo_res;
            int64_t mapped = mmap_raw_with_fixed(
                addr, aligned, vprot, VM_MAP_SHARED | VM_MAP_INHERIT,
                vmo, 0, flags);
            (void)sys_handle_close(vmo);
            if (mapped < (int64_t)USER_MMAP_BASE) {
                return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
            }
            silt_sys_lock(&g_anon_pool_lock);
            g_silt_mapped_pages += aligned / USER_PAGE_SIZE;
            silt_sys_unlock(&g_anon_pool_lock);
            return (long)mapped;
        }
        if ((flags & MAP_PRIVATE) == 0) return -EINVAL;
        if (addr == NULL && (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) == 0
            && vprot == (VM_PROT_READ | VM_PROT_WRITE)
            && aligned <= 512U * 1024U) {
            uintptr_t pooled = anon_pool_alloc(aligned / USER_PAGE_SIZE);
            if (pooled) return (long)pooled;
        }
        int64_t mapped = mmap_raw_with_fixed(
            addr, aligned, vprot,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
            NEVA_INVALID_HANDLE, 0, flags);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
        }
        silt_sys_lock(&g_anon_pool_lock);
        anon_region_record_locked((uintptr_t)mapped, aligned, prot);
        g_silt_mapped_pages += aligned / USER_PAGE_SIZE;
        silt_sys_unlock(&g_anon_pool_lock);
        return (long)mapped;
    }

    if (offset < 0 || ((uint64_t)offset & (USER_PAGE_SIZE - 1U)) != 0) return -EINVAL;
    uint32_t sharing = (flags & MAP_SHARED) ? VM_MAP_SHARED
        : ((flags & MAP_PRIVATE) ? VM_MAP_PRIVATE : 0);
    if (sharing == 0) return -EINVAL;

    int desc_idx = -1;
    SiltSysDesc* d = silt_sys_fd_acquire(fd, &desc_idx, NULL);
    if (!d) return -EBADF;
    long ret = -EACCES;
    if (d->kind == SILT_SYS_DRM) {
        ret = silt_sys_drm_mmap(d, addr, len, prot, flags, offset);
        silt_sys_fd_release(desc_idx);
        return ret;
    }
    if ((flags & MAP_FIXED) != 0 && (flags & MAP_FIXED_NOREPLACE) == 0) {
        anon_pool_detach_overlap((uintptr_t)addr, aligned);
        silt_sys_lock(&g_anon_pool_lock);
        anon_region_remove_locked((uintptr_t)addr, aligned);
        silt_sys_unlock(&g_anon_pool_lock);
    }
    if ((d->kind == SILT_SYS_SHM || d->kind == SILT_SYS_DRM_PRIME) && d->handle) {
        int64_t mapped = mmap_raw_with_fixed(
            addr, aligned, vprot, sharing | VM_MAP_INHERIT,
            d->handle, (uint64_t)offset, flags);
        silt_sys_fd_release(desc_idx);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            if (mapped == NEVA_STATUS_ALREADY_EXISTS) return -EEXIST;
            return mapped == NEVA_STATUS_ACCESS_DENIED ? -EACCES : -ENOMEM;
        }
        return (long)mapped;
    }

    if (d->kind == SILT_SYS_FILE && d->handle
        && sharing == VM_MAP_SHARED && (vprot & VM_PROT_WRITE) != 0) {
        ret = mmap_shared_writable_file(
            fd, d, addr, aligned, vprot, flags, offset);
        silt_sys_fd_release(desc_idx);
        return ret;
    }
    if (d->kind == SILT_SYS_FILE && d->handle
        && (sharing == VM_MAP_PRIVATE || (vprot & VM_PROT_WRITE) == 0)) {
        if (sharing == VM_MAP_SHARED) {
            long pager_rc = mmap_file_pager(
                d->handle, addr, aligned, vprot, VM_MAP_SHARED, flags, offset);
            if (pager_rc != -ENOSYS) {
                silt_sys_fd_release(desc_idx);
                return pager_rc;
            }
        }
        if (sharing == VM_MAP_PRIVATE
            && addr == NULL && (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) == 0
            && (vprot & VM_PROT_EXEC) == 0 && aligned <= 128U * 1024U) {
            uintptr_t pooled = anon_pool_alloc(aligned / USER_PAGE_SIZE);
            if (pooled) {
                size_t got = 0;
                while (got < aligned) {
                    long r = silt_sys_pread64(
                        fd, (uint8_t*)pooled + got, aligned - got,
                        offset + (off_t)got);
                    if (r < 0) {
                        (void)silt_sys_munmap((void*)pooled, aligned);
                        silt_sys_fd_release(desc_idx);
                        return r;
                    }
                    if (r == 0) break;
                    got += (size_t)r;
                }
                silt_sys_lock(&g_anon_pool_lock);
                for (uint32_t ci = 0; ci < ANON_POOL_MAX_CHUNKS; ci++) {
                    SiltAnonChunk* fc = &g_anon_pool[ci];
                    if (!fc->in_use) continue;
                    uintptr_t fc_end = fc->base + fc->npages * USER_PAGE_SIZE;
                    if (pooled >= fc->base && pooled + aligned <= fc_end) {
                        size_t ffirst = (pooled - fc->base) / USER_PAGE_SIZE;
                        size_t fcount = aligned / USER_PAGE_SIZE;
                        for (size_t p = ffirst; p < ffirst + fcount; p++) {
                            pool_bit_set(fc->file_backed_bits, p, 1);
                        }
                        break;
                    }
                }
                silt_sys_unlock(&g_anon_pool_lock);
                if (vprot != (VM_PROT_READ | VM_PROT_WRITE)) {
                    long prc = silt_sys_mprotect((void*)pooled, aligned, prot);
                    if (prc < 0) {
                        (void)silt_sys_munmap((void*)pooled, aligned);
                        silt_sys_fd_release(desc_idx);
                        return prc;
                    }
                }
                silt_sys_fd_release(desc_idx);
                return (long)pooled;
            }
        }
        if (sharing == VM_MAP_PRIVATE && (vprot & VM_PROT_WRITE) == 0) {
            long pager_rc = mmap_file_pager(
                d->handle, addr, aligned, vprot, VM_MAP_PRIVATE, flags, offset);
            if (pager_rc != -ENOSYS) {
                silt_sys_fd_release(desc_idx);
                return pager_rc;
            }
        }
        int64_t mapped = mmap_raw_with_fixed(
            addr, aligned, VM_PROT_READ | VM_PROT_WRITE,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
            NEVA_INVALID_HANDLE, 0, flags);
        if (mapped < (int64_t)USER_MMAP_BASE) {
            silt_sys_fd_release(desc_idx);
            return mapped == NEVA_STATUS_ALREADY_EXISTS ? -EEXIST : -ENOMEM;
        }
        long r = silt_sys_pread64(fd, (void*)(uintptr_t)mapped, aligned, offset);
        if (r < 0) {
            (void)sys_munmap((void*)(uintptr_t)mapped, aligned);
            silt_sys_fd_release(desc_idx);
            return r;
        }
        if (vprot != (VM_PROT_READ | VM_PROT_WRITE)) {
            if (sys_mprotect((void*)(uintptr_t)mapped, aligned, vprot) != NEVA_STATUS_OK) {
                (void)sys_munmap((void*)(uintptr_t)mapped, aligned);
                silt_sys_fd_release(desc_idx);
                return -EACCES;
            }
        }
        silt_sys_fd_release(desc_idx);
        return (long)mapped;
    }
    silt_sys_fd_release(desc_idx);
    return ret;
}

static SiltAnonChunk* find_anon_chunk_locked(uintptr_t uaddr, size_t aligned) {
    for (uint32_t i = 0; i < ANON_POOL_MAX_CHUNKS; i++) {
        SiltAnonChunk* c = &g_anon_pool[i];
        if (!c->in_use) continue;
        uintptr_t c_end = c->base + c->npages * USER_PAGE_SIZE;
        if (uaddr >= c->base && uaddr + aligned <= c_end) {
            return c;
        }
    }
    return NULL;
}

static SiltAnonChunk* find_anon_chunk_by_base_locked(uintptr_t base) {
    for (uint32_t i = 0; i < ANON_POOL_MAX_CHUNKS; i++) {
        SiltAnonChunk* c = &g_anon_pool[i];
        if (c->in_use && c->base == base) return c;
    }
    return NULL;
}

static int anon_chunk_should_unmap_locked(const SiltAnonChunk* c,
                                          size_t freed_first,
                                          size_t freed_count) {
    for (size_t p = 0; p < c->npages; p++) {
        if (pool_bit_get(c->external_bits, p)) return 0;
        if (p >= freed_first && p < freed_first + freed_count) continue;
        if (pool_bit_get(c->used_bits, p)) return 0;
    }
    size_t active_chunks = 0;
    for (uint32_t j = 0; j < ANON_POOL_MAX_CHUNKS; j++) {
        if (g_anon_pool[j].in_use) active_chunks++;
    }
    return active_chunks > 1U || c->npages >= 32U;
}

static void anon_chunk_unmap_nonexternal_locked(SiltAnonChunk* c) {
    uintptr_t base = c->base;
    size_t npages = c->npages;
    uint64_t ext[2] = { c->external_bits[0], c->external_bits[1] };
    *c = (SiltAnonChunk){ 0 };
    silt_sys_unlock(&g_anon_pool_lock);
    size_t p = 0;
    while (p < npages) {
        while (p < npages && pool_bit_get(ext, p)) p++;
        if (p >= npages) break;
        size_t run_start = p;
        while (p < npages && !pool_bit_get(ext, p)) p++;
        (void)sys_munmap((void*)(base + run_start * USER_PAGE_SIZE),
                         (p - run_start) * USER_PAGE_SIZE);
    }
}

long silt_sys_munmap(void* addr, size_t len) {
    if (!addr || len == 0 || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    size_t aligned = page_align(len);
    uintptr_t uaddr = (uintptr_t)addr;
    if ((uaddr & (USER_PAGE_SIZE - 1U)) == 0 && aligned <= UINTPTR_MAX - uaddr) {
        silt_sys_lock(&g_anon_pool_lock);
        SiltAnonChunk* c = find_anon_chunk_locked(uaddr, aligned);
        if (c) {
            size_t first = (uaddr - c->base) / USER_PAGE_SIZE;
            size_t count = aligned / USER_PAGE_SIZE;
            if (!chunk_range_clean_in_pool_locked(c, first, count)) {
                silt_sys_unlock(&g_anon_pool_lock);
                goto unmap_raw;
            }
            int has_prot_dirty = 0;
            for (size_t p = first; p < first + count; p++) {
                if (pool_bit_get(c->prot_dirty_bits, p)) {
                    has_prot_dirty = 1;
                    break;
                }
            }
            if (anon_chunk_should_unmap_locked(c, first, count)) {
                uintptr_t unmap_base = c->base;
                size_t unmap_len = c->npages * USER_PAGE_SIZE;
                *c = (SiltAnonChunk){ 0 };
                if (g_silt_mapped_pages >= count) g_silt_mapped_pages -= count;
                else g_silt_mapped_pages = 0;
                silt_sys_unlock(&g_anon_pool_lock);
                (void)sys_munmap((void*)unmap_base, unmap_len);
                return 0;
            }
            if (has_prot_dirty || count >= 4U) {
                uintptr_t chunk_base = c->base;
                for (size_t p = first; p < first + count; p++) {
                    pool_bit_set(c->used_bits, p, 1);
                }
                silt_sys_unlock(&g_anon_pool_lock);
                NevaStatus st = NEVA_STATUS_OK;
                if (has_prot_dirty) {
                    st = sys_mprotect(
                        (void*)uaddr, aligned, VM_PROT_READ | VM_PROT_WRITE);
                }
                int discarded = 0;
                if (st == NEVA_STATUS_OK && count >= 4U) {
                    discarded = (sys_madvise((void*)uaddr, aligned,
                                             VM_MADV_DONTNEED)
                                 == NEVA_STATUS_OK);
                }
                silt_sys_lock(&g_anon_pool_lock);
                c = find_anon_chunk_by_base_locked(chunk_base);
                if (!c || st != NEVA_STATUS_OK) {
                    silt_sys_unlock(&g_anon_pool_lock);
                    return 0;
                }
                for (size_t p = first; p < first + count; p++) {
                    pool_bit_set(c->prot_dirty_bits, p, 0);
                    pool_bit_set(c->file_backed_bits, p, 0);
                    pool_bit_set(c->dirty_bits, p, discarded ? 0 : 1);
                    pool_bit_set(c->used_bits, p, 0);
                    c->page_prot[p] = (uint8_t)(PROT_READ | PROT_WRITE);
                }
            } else {
                for (size_t p = first; p < first + count; p++) {
                    pool_bit_set(c->file_backed_bits, p, 0);
                    pool_bit_set(c->used_bits, p, 0);
                    pool_bit_set(c->dirty_bits, p, 1);
                    c->page_prot[p] = (uint8_t)(PROT_READ | PROT_WRITE);
                }
            }
            if (g_silt_mapped_pages >= count) g_silt_mapped_pages -= count;
            else g_silt_mapped_pages = 0;
            if (anon_chunk_should_unmap_locked(c, 0, 0)) {
                uintptr_t unmap_base = c->base;
                size_t unmap_len = c->npages * USER_PAGE_SIZE;
                *c = (SiltAnonChunk){ 0 };
                silt_sys_unlock(&g_anon_pool_lock);
                (void)sys_munmap((void*)unmap_base, unmap_len);
                return 0;
            }
            if ((c->external_bits[0] | c->external_bits[1]) != 0
                && c->used_bits[0] == c->external_bits[0]
                && c->used_bits[1] == c->external_bits[1]) {
                anon_chunk_unmap_nonexternal_locked(c);
                return 0;
            }
            silt_sys_unlock(&g_anon_pool_lock);
            return 0;
        }
        silt_sys_unlock(&g_anon_pool_lock);
    }
unmap_raw:
    if ((uaddr & (USER_PAGE_SIZE - 1U)) == 0) {
        anon_pool_detach_overlap(uaddr, aligned);
        silt_sys_lock(&g_anon_pool_lock);
        anon_region_remove_locked(uaddr, aligned);
        silt_sys_unlock(&g_anon_pool_lock);
    }
    if (sys_munmap(addr, aligned) == NEVA_STATUS_OK) {
        size_t pages = aligned / USER_PAGE_SIZE;
        silt_sys_lock(&g_anon_pool_lock);
        if (g_silt_mapped_pages >= pages) g_silt_mapped_pages -= pages;
        else g_silt_mapped_pages = 0;
        silt_sys_unlock(&g_anon_pool_lock);
        return 0;
    }
    return -EINVAL;
}

long silt_sys_mprotect(void* addr, size_t len, int prot) {
    if (!addr || len == 0 || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    VmProt vprot = 0;
    if (prot & PROT_READ) vprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vprot |= (VM_PROT_READ | VM_PROT_WRITE);
    if (prot & PROT_EXEC) vprot |= VM_PROT_EXEC;
    size_t aligned = page_align(len);
    uintptr_t uaddr = (uintptr_t)addr;
    if ((uaddr & (USER_PAGE_SIZE - 1U)) == 0 && aligned <= UINTPTR_MAX - uaddr) {
        silt_sys_lock(&g_anon_pool_lock);
        SiltAnonChunk* c = find_anon_chunk_locked(uaddr, aligned);
        if (c) {
            uintptr_t chunk_base = c->base;
            size_t first = (uaddr - chunk_base) / USER_PAGE_SIZE;
            size_t count = aligned / USER_PAGE_SIZE;
            if (!chunk_range_clean_in_pool_locked(c, first, count)) {
                silt_sys_unlock(&g_anon_pool_lock);
                return sys_mprotect(addr, aligned, vprot) == NEVA_STATUS_OK
                    ? 0 : -EACCES;
            }
            if (vprot == (VM_PROT_READ | VM_PROT_WRITE)) {
                int has_prot_dirty = 0;
                for (size_t p = first; p < first + count; p++) {
                    if (pool_bit_get(c->prot_dirty_bits, p)) {
                        has_prot_dirty = 1;
                        break;
                    }
                }
                if (!has_prot_dirty) {
                    silt_sys_unlock(&g_anon_pool_lock);
                    return 0;
                }
            }
            silt_sys_unlock(&g_anon_pool_lock);
            if (sys_mprotect(addr, aligned, vprot) != NEVA_STATUS_OK) {
                return -EACCES;
            }
            silt_sys_lock(&g_anon_pool_lock);
            c = find_anon_chunk_by_base_locked(chunk_base);
            if (c) {
                int dirty_val = (vprot == (VM_PROT_READ | VM_PROT_WRITE)) ? 0 : 1;
                uint8_t pbits = (uint8_t)(prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
                for (size_t p = first; p < first + count; p++) {
                    pool_bit_set(c->prot_dirty_bits, p, dirty_val);
                    c->page_prot[p] = pbits;
                }
            }
            silt_sys_unlock(&g_anon_pool_lock);
            return 0;
        }
        silt_sys_unlock(&g_anon_pool_lock);
    }
    if (sys_mprotect(addr, aligned, vprot) != NEVA_STATUS_OK) return -EACCES;
    if ((uaddr & (USER_PAGE_SIZE - 1U)) == 0 && aligned <= UINTPTR_MAX - uaddr) {
        silt_sys_lock(&g_anon_pool_lock);
        anon_region_set_prot_locked(uaddr, aligned, prot);
        silt_sys_unlock(&g_anon_pool_lock);
    }
    return 0;
}

static long mremap_move_anon(void* old_addr, size_t old_aligned,
                             size_t new_aligned, int flags, void* new_addr,
                             const uint8_t* old_page_prots,
                             size_t old_prot_pages, int fallback_prot) {
    int map_flags = MAP_PRIVATE | MAP_ANONYMOUS
        | ((flags & MREMAP_FIXED) ? MAP_FIXED : 0);
    long dst = silt_sys_mmap(
        (flags & MREMAP_FIXED) ? new_addr : NULL,
        new_aligned, PROT_READ | PROT_WRITE, map_flags, -1, 0);
    if (dst < 0) return dst;

    size_t copy_pages = (old_aligned < new_aligned ? old_aligned : new_aligned)
        / USER_PAGE_SIZE;
    size_t new_pages = new_aligned / USER_PAGE_SIZE;
    int tail_prot = fallback_prot;
    if (old_page_prots && old_prot_pages > 0) {
        tail_prot = (int)old_page_prots[old_prot_pages - 1U];
    }

    for (size_t p = 0; p < copy_pages; p++) {
        int pp = (old_page_prots && p < old_prot_pages)
            ? (int)old_page_prots[p] : fallback_prot;
        if ((pp & PROT_READ) != 0) {
            memcpy((uint8_t*)(uintptr_t)dst + p * USER_PAGE_SIZE,
                   (const uint8_t*)old_addr + p * USER_PAGE_SIZE,
                   USER_PAGE_SIZE);
        }
    }

    size_t p = 0;
    while (p < new_pages) {
        int run_prot = (old_page_prots && p < old_prot_pages)
            ? (int)old_page_prots[p] : tail_prot;
        size_t run_end = p + 1U;
        while (run_end < new_pages) {
            int next_prot = (old_page_prots && run_end < old_prot_pages)
                ? (int)old_page_prots[run_end] : tail_prot;
            if (next_prot != run_prot) break;
            run_end++;
        }
        if (run_prot != (PROT_READ | PROT_WRITE)) {
            long prc = silt_sys_mprotect(
                (uint8_t*)(uintptr_t)dst + p * USER_PAGE_SIZE,
                (run_end - p) * USER_PAGE_SIZE, run_prot);
            if (prc < 0) {
                (void)silt_sys_munmap((void*)(uintptr_t)dst, new_aligned);
                return prc;
            }
        }
        p = run_end;
    }

    (void)silt_sys_munmap(old_addr, old_aligned);
    return dst;
}

long silt_sys_mremap(void* old_addr, size_t old_size, size_t new_size,
                     int flags, void* new_addr) {
    if ((flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED)) != 0
        || ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE))
        || !old_addr
        || ((uintptr_t)old_addr & (USER_PAGE_SIZE - 1U)) != 0
        || old_size == 0 || new_size == 0) {
        return -EINVAL;
    }
    if (old_size > SIZE_MAX - (USER_PAGE_SIZE - 1U)
        || new_size > SIZE_MAX - (USER_PAGE_SIZE - 1U)) {
        return -ENOMEM;
    }
    size_t old_aligned = page_align(old_size);
    size_t new_aligned = page_align(new_size);
    uintptr_t old_u = (uintptr_t)old_addr;
    if (old_aligned > UINTPTR_MAX - old_u) return -EINVAL;

    if ((flags & MREMAP_FIXED) != 0) {
        uintptr_t new_u = (uintptr_t)new_addr;
        if (!new_addr || (new_u & (USER_PAGE_SIZE - 1U)) != 0
            || new_aligned > UINTPTR_MAX - new_u) {
            return -EINVAL;
        }
        if (new_u + new_aligned > old_u && new_u < old_u + old_aligned) {
            return -EINVAL;
        }
    }

    uint8_t saved_prots[ANON_POOL_MAX_PAGES];
    size_t saved_prot_pages = 0;
    int fallback_prot = PROT_READ | PROT_WRITE;

    silt_sys_lock(&g_anon_pool_lock);
    SiltAnonChunk* c = find_anon_chunk_locked(old_u, old_aligned);
    int in_pool = c != NULL && chunk_range_clean_in_pool_locked(
        c, (old_u - c->base) / USER_PAGE_SIZE, old_aligned / USER_PAGE_SIZE);
    if (in_pool) {
        size_t first = (old_u - c->base) / USER_PAGE_SIZE;
        size_t count = old_aligned / USER_PAGE_SIZE;
        if (count > ANON_POOL_MAX_PAGES) count = ANON_POOL_MAX_PAGES;
        for (size_t p = 0; p < count; p++) {
            saved_prots[p] = c->page_prot[first + p];
        }
        saved_prot_pages = count;
    } else {
        for (uint32_t i = 0; i < ANON_REGION_MAX; i++) {
            const SiltAnonRegion* r = &g_anon_regions[i];
            if (r->in_use && old_u >= r->base && old_u < r->base + r->len) {
                fallback_prot = (int)r->prot;
                break;
            }
        }
    }
    silt_sys_unlock(&g_anon_pool_lock);
    if (in_pool) {
        if ((flags & MREMAP_FIXED) == 0 && new_aligned <= old_aligned) {
            if (new_aligned < old_aligned) {
                (void)silt_sys_munmap(
                    (uint8_t*)old_addr + new_aligned, old_aligned - new_aligned);
            }
            return (long)old_u;
        }
        if ((flags & MREMAP_MAYMOVE) == 0) return -ENOMEM;
        return mremap_move_anon(old_addr, old_aligned, new_aligned, flags,
                                new_addr, saved_prots, saved_prot_pages,
                                fallback_prot);
    }

    if ((flags & MREMAP_FIXED) != 0) {
        anon_pool_detach_overlap((uintptr_t)new_addr, new_aligned);
        silt_sys_lock(&g_anon_pool_lock);
        anon_region_remove_locked((uintptr_t)new_addr, new_aligned);
        silt_sys_unlock(&g_anon_pool_lock);
    }

    uint32_t kflags = ((flags & MREMAP_MAYMOVE) ? NEVA_MREMAP_MAYMOVE : 0U)
        | ((flags & MREMAP_FIXED) ? NEVA_MREMAP_FIXED : 0U);
    int64_t kres = sys_mremap_raw(
        old_addr, old_aligned, new_aligned, kflags, new_addr);
    if (kres >= (int64_t)USER_MMAP_BASE) {
        size_t old_pages = old_aligned / USER_PAGE_SIZE;
        size_t new_pages = new_aligned / USER_PAGE_SIZE;
        silt_sys_lock(&g_anon_pool_lock);
        anon_region_remove_locked(old_u, old_aligned);
        anon_region_record_locked((uintptr_t)kres, new_aligned, fallback_prot);
        if (new_pages >= old_pages) {
            g_silt_mapped_pages += (new_pages - old_pages);
        } else {
            size_t delta = old_pages - new_pages;
            g_silt_mapped_pages = g_silt_mapped_pages >= delta
                ? (g_silt_mapped_pages - delta) : 0;
        }
        silt_sys_unlock(&g_anon_pool_lock);
        return (long)kres;
    }
    if (kres == NEVA_STATUS_NOT_SUPPORTED && (flags & MREMAP_MAYMOVE) != 0) {
        return mremap_move_anon(old_addr, old_aligned, new_aligned, flags,
                                new_addr, NULL, 0, fallback_prot);
    }
    return -silt_sys_status_errno((NevaStatus)kres);
}

long silt_sys_msync(void* addr, size_t len, int flags) {
    uintptr_t uaddr = (uintptr_t)addr;
    if ((uaddr & (USER_PAGE_SIZE - 1U)) != 0) return -EINVAL;
    if ((flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) != 0) return -EINVAL;
    if ((flags & MS_ASYNC) != 0 && (flags & MS_SYNC) != 0) return -EINVAL;
    if (len == 0U) return 0;
    if (!addr || len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -ENOMEM;
    size_t aligned = page_align(len);
    if (aligned > UINTPTR_MAX - uaddr) return -ENOMEM;

    // Neva kernel enforces strict flag/deadline pairing:
    //   NEVA_MSYNC_ASYNC requires deadline_ns == 0 and cannot be combined with
    //   NEVA_MSYNC_INVALIDATE; synchronous writeback / invalidate use
    //   NEVA_DEADLINE_INFINITE.
    uint32_t neva_flags = 0U;
    uint64_t deadline = NEVA_DEADLINE_INFINITE;
    if ((flags & MS_INVALIDATE) != 0) {
        neva_flags = NEVA_MSYNC_INVALIDATE;
    } else if ((flags & MS_ASYNC) != 0) {
        neva_flags = NEVA_MSYNC_ASYNC;
        deadline = 0ULL;
    }

    NevaStatus st = sys_msync((void*)uaddr, aligned, neva_flags, deadline);
    if (st == NEVA_STATUS_INVALID_ARGUMENT
        && aligned > (size_t)NEVA_MSYNC_MAX_PAGES * USER_PAGE_SIZE) {
        // Chunk into NEVA_MSYNC_MAX_PAGES batches for pre-wave kernels.
        size_t chunk_max = (size_t)NEVA_MSYNC_MAX_PAGES * USER_PAGE_SIZE;
        size_t off = 0;
        st = NEVA_STATUS_OK;
        while (off < aligned) {
            size_t step = aligned - off;
            if (step > chunk_max) step = chunk_max;
            st = sys_msync((void*)(uaddr + off), step, neva_flags, deadline);
            if (st != NEVA_STATUS_OK) break;
            off += step;
        }
    }
    if (st == NEVA_STATUS_OK) return 0;
    if (st == NEVA_STATUS_IO) return -EIO;
    if (st == NEVA_STATUS_BUSY) return -EBUSY;
    if (st == NEVA_STATUS_INTERRUPTED) return -EINTR;
    if (st == NEVA_STATUS_FAULT) return -ENOMEM;
    // Non-pager mappings (private/anonymous or /tmp fallback VMOs) succeed per POSIX.
    return 0;
}

static void zero_anon_range(uintptr_t start, size_t bytes, int prot) {
    if (bytes == 0) return;
    if ((prot & PROT_WRITE) != 0) {
        memset((void*)start, 0, bytes);
        return;
    }
    VmProt orig = VM_PROT_NONE;
    if (prot & PROT_READ) orig |= VM_PROT_READ;
    if (prot & PROT_EXEC) orig |= VM_PROT_EXEC;
    if (sys_mprotect((void*)start, bytes, VM_PROT_READ | VM_PROT_WRITE) == NEVA_STATUS_OK) {
        memset((void*)start, 0, bytes);
        (void)sys_mprotect((void*)start, bytes, orig);
    }
}

static void discard_anon_range(uintptr_t start, size_t bytes, int prot) {
    if (bytes == 0) return;
    // SILT-H09: Return resident private anonymous/heap pages directly to PMM
    // via SYS_MADVISE(VM_MADV_DONTNEED) instead of faulting/zeroing them.
    NevaStatus st = sys_madvise((void*)start, bytes, VM_MADV_DONTNEED);
    if (st == NEVA_STATUS_OK) return;
    if (st == NEVA_STATUS_NOT_SUPPORTED) {
        zero_anon_range(start, bytes, prot);
    }
}

long silt_sys_madvise(void* addr, size_t len, int advice) {
    uintptr_t uaddr = (uintptr_t)addr;
    if ((uaddr & (USER_PAGE_SIZE - 1U)) != 0) return -EINVAL;
    if (len == 0) return 0;
    if (len > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return -EINVAL;
    size_t aligned = page_align(len);
    if (aligned > UINTPTR_MAX - uaddr) return -EINVAL;

    switch (advice) {
        case MADV_NORMAL:
        case MADV_RANDOM:
        case MADV_SEQUENTIAL:
        case MADV_WILLNEED:
#ifdef MADV_FREE
        case MADV_FREE:
#endif
#ifdef MADV_HUGEPAGE
        case MADV_HUGEPAGE:
#endif
#ifdef MADV_NOHUGEPAGE
        case MADV_NOHUGEPAGE:
#endif
#ifdef MADV_MERGEABLE
        case MADV_MERGEABLE:
#endif
#ifdef MADV_UNMERGEABLE
        case MADV_UNMERGEABLE:
#endif
#ifdef MADV_DONTDUMP
        case MADV_DONTDUMP:
#endif
#ifdef MADV_DODUMP
        case MADV_DODUMP:
#endif
#ifdef MADV_COLD
        case MADV_COLD:
#endif
#ifdef MADV_PAGEOUT
        case MADV_PAGEOUT:
#endif
            return 0;
        case MADV_DONTNEED: {
            uintptr_t uend = uaddr + aligned;
            typedef struct { uintptr_t start; size_t len; int prot; } ZeroSpan;
            ZeroSpan spans[64];
            uintptr_t cursor = uaddr;

            while (cursor < uend) {
                size_t span_count = 0;
                uintptr_t max_covered = cursor;
                int truncated = 0;

                silt_sys_lock(&g_anon_pool_lock);
                for (uint32_t ci = 0; ci < ANON_POOL_MAX_CHUNKS; ci++) {
                    SiltAnonChunk* c = &g_anon_pool[ci];
                    if (!c->in_use) continue;
                    uintptr_t c_end = c->base + c->npages * USER_PAGE_SIZE;
                    if (uend <= c->base || cursor >= c_end) continue;
                    uintptr_t ov_start = cursor > c->base ? cursor : c->base;
                    uintptr_t ov_end = uend < c_end ? uend : c_end;
                    size_t p_start = (ov_start - c->base) / USER_PAGE_SIZE;
                    size_t p_end = (ov_end - c->base) / USER_PAGE_SIZE;
                    size_t p = p_start;
                    while (p < p_end) {
                        if (pool_bit_get(c->external_bits, p)
                            || !pool_bit_get(c->used_bits, p)
                            || pool_bit_get(c->file_backed_bits, p)) {
                            p++;
                            continue;
                        }
                        if (span_count >= 64U) {
                            truncated = 1;
                            break;
                        }
                        uint8_t pp = c->page_prot[p];
                        size_t run_end = p + 1U;
                        while (run_end < p_end
                               && !pool_bit_get(c->external_bits, run_end)
                               && pool_bit_get(c->used_bits, run_end)
                               && !pool_bit_get(c->file_backed_bits, run_end)
                               && c->page_prot[run_end] == pp) {
                            run_end++;
                        }
                        uintptr_t s_start = c->base + p * USER_PAGE_SIZE;
                        uintptr_t s_end = c->base + run_end * USER_PAGE_SIZE;
                        spans[span_count++] = (ZeroSpan){
                            .start = s_start,
                            .len = s_end - s_start,
                            .prot = (int)pp,
                        };
                        if (s_end > max_covered) max_covered = s_end;
                        p = run_end;
                    }
                    if (truncated) break;
                }
                if (!truncated) {
                    for (uint32_t ri = 0; ri < ANON_REGION_MAX; ri++) {
                        const SiltAnonRegion* r = &g_anon_regions[ri];
                        if (!r->in_use) continue;
                        uintptr_t r_end = r->base + r->len;
                        if (uend <= r->base || cursor >= r_end) continue;
                        if (span_count >= 64U) {
                            truncated = 1;
                            break;
                        }
                        uintptr_t ov_start = cursor > r->base ? cursor : r->base;
                        uintptr_t ov_end = uend < r_end ? uend : r_end;
                        spans[span_count++] = (ZeroSpan){
                            .start = ov_start,
                            .len = ov_end - ov_start,
                            .prot = (int)r->prot,
                        };
                        if (ov_end > max_covered) max_covered = ov_end;
                    }
                }
                silt_sys_unlock(&g_anon_pool_lock);

                for (size_t i = 0; i < span_count; i++) {
                    discard_anon_range(spans[i].start, spans[i].len, spans[i].prot);
                }
                if (!truncated || max_covered <= cursor) break;
                cursor = max_covered;
            }
            // Also discard brk() heap pages covered by [uaddr, uend) (mallocng).
            silt_sys_lock(&g_anon_pool_lock);
            uintptr_t bfloor = g_brk_floor;
            uintptr_t bcur = g_brk_cur;
            silt_sys_unlock(&g_anon_pool_lock);
            if (bcur > bfloor) {
                uintptr_t bstart = page_align(bfloor);
                uintptr_t bend = bcur & ~(uintptr_t)(USER_PAGE_SIZE - 1U);
                if (bend > bstart) {
                    uintptr_t ov_start = uaddr > bstart ? uaddr : bstart;
                    uintptr_t ov_end = uend < bend ? uend : bend;
                    if (ov_end > ov_start) {
                        discard_anon_range(
                            ov_start, ov_end - ov_start, PROT_READ | PROT_WRITE);
                    }
                }
            }
            return 0;
        }
#ifdef MADV_WIPEONFORK
        case MADV_WIPEONFORK:
#endif
#ifdef MADV_KEEPONFORK
        case MADV_KEEPONFORK:
#endif
#ifdef MADV_DONTFORK
        case MADV_DONTFORK:
#endif
#ifdef MADV_DOFORK
        case MADV_DOFORK:
#endif
#ifdef MADV_REMOVE
        case MADV_REMOVE:
#endif
#ifdef MADV_HWPOISON
        case MADV_HWPOISON:
#endif
#ifdef MADV_SOFT_OFFLINE
        case MADV_SOFT_OFFLINE:
#endif
        default:
            return -EINVAL;
    }
}

long silt_sys_brk(uintptr_t addr) {
    silt_sys_lock(&g_anon_pool_lock);
    if (__builtin_expect(g_brk_cur == 0, 0)) {
        uintptr_t cur = (uintptr_t)sys_sbrk(0);
        if (cur == (uintptr_t)-1) {
            silt_sys_unlock(&g_anon_pool_lock);
            return -ENOMEM;
        }
        g_brk_floor = cur;
        g_brk_cur = cur;
    }
    uintptr_t cur = g_brk_cur;
    if (addr == 0 || addr == cur || addr < g_brk_floor) {
        silt_sys_unlock(&g_anon_pool_lock);
        return (long)cur;
    }
    // Forward both growth and shrink requests to kernel sys_sbrk (SILT-H11).
    int64_t delta = (addr > cur)
        ? (int64_t)(addr - cur)
        : -(int64_t)(cur - addr);
    uintptr_t prev = (uintptr_t)sys_sbrk(delta);
    if (prev == (uintptr_t)-1) {
        silt_sys_unlock(&g_anon_pool_lock);
        return (long)cur;
    }
    g_brk_cur = addr;
    silt_sys_unlock(&g_anon_pool_lock);
    return (long)addr;
}
