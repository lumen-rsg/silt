#include "vfsd_internal.h"

#define VFSD_TMP_CHUNK_PAGES 16U
#define VFSD_TMP_CHUNK_BYTES (VFSD_TMP_CHUNK_PAGES * VFSD_TMP_PAGE_SIZE)
#define VFSD_TMP_MAX_CHUNKS 256U
#define VFSD_TMP_POOL_PAGES_MAX (VFSD_TMP_MAX_CHUNKS * VFSD_TMP_CHUNK_PAGES)
#define VFSD_TMP_BITMAP_WORDS (VFSD_TMP_POOL_PAGES_MAX / 64U)

#define VFSD_TMP_LOCK_MAX 64U
#define VFSD_TMP_LOCK_REAP_INTERVAL_MS 20ULL
#define VFSD_TMP_REAP_PROC_BYTES (32U * 1024U)
#define VFSD_TMP_REAP_PROC_CAP \
    (VFSD_TMP_REAP_PROC_BYTES / (uint32_t)sizeof(NevaProcInfoExV1))

#define VFSD_S_IFREG 0100000U
#define VFSD_S_IFLNK 0120000U

typedef struct {
    uint32_t data_length;
    uint32_t generation;
    uint32_t change_generation;
    uint32_t name_hash;
    uint64_t mtime_sec;
    uint16_t mode;
    uint16_t uid;
    uint16_t gid;
    uint16_t parent_slot;
    uint16_t lock_count;
    uint16_t page_count;
    uint16_t child_count;
    uint8_t present;
    uint8_t unlinked;
    uint8_t kind;
    uint8_t name_length;
    char name[NEVA_FS_COMPONENT_MAX];
    uint16_t pages[VFSD_TMP_FILE_MAX_PAGES];
} VfsTmpNode;

typedef struct {
    uint16_t active_count;
    uint16_t high_water;
    uint16_t orphan_count;
    uint16_t reserved0;
    VfsTmpNode nodes[VFSD_TMP_SLOTS];
} VfsTmpUnit;

typedef struct {
    uint8_t active;
    uint8_t kind;
    uint16_t unit;
    uint32_t slot;
    uint32_t generation;
    uint32_t owner_pid;
    uint64_t start;
    uint64_t end;
} VfsTmpLock;

static VfsTmpUnit* g_tmp_units[INITD_MAX_UNITS];
static uint8_t* g_tmp_chunks[VFSD_TMP_MAX_CHUNKS];
static uint64_t g_tmp_page_free_bitmap[VFSD_TMP_BITMAP_WORDS];
static uint16_t g_tmp_chunk_used[VFSD_TMP_MAX_CHUNKS];
static uint32_t g_tmp_mapped_chunks;
static uint16_t g_tmp_alloc_scratch[VFSD_TMP_FILE_MAX_PAGES];

static VfsTmpLock g_tmp_locks[VFSD_TMP_LOCK_MAX];
static uint64_t g_tmp_lock_used_mask;
static uint32_t g_tmp_lock_active;
static NevaProcInfoExV1* g_tmp_reap_procs;
static uint64_t g_tmp_last_reap_ms;

static void private_tmp_reap_all_units_orphans(void);

static VfsTmpUnit* private_tmp_get_or_alloc_unit(uint16_t unit) {
    if (unit >= INITD_MAX_UNITS) return NULL;
    if (g_tmp_units[unit]) return g_tmp_units[unit];
    VfsTmpUnit* state = (VfsTmpUnit*)vfsd_mmap_anon(sizeof(VfsTmpUnit));
    if (!state) return NULL;
    state->active_count = 1U;
    state->high_water = 1U;
    state->orphan_count = 0U;
    state->nodes[0].present = 1U;
    state->nodes[0].unlinked = 0U;
    state->nodes[0].kind = NEVA_FS_KIND_DIRECTORY;
    state->nodes[0].parent_slot = 0U;
    state->nodes[0].generation = 1U;
    state->nodes[0].change_generation = 1U;
    state->nodes[0].mode = 0777U;
    state->nodes[0].mtime_sec = vfsd_now_sec();
    g_tmp_units[unit] = state;
    return state;
}

static inline uint8_t* private_tmp_page_ptr(uint16_t encoded_idx) {
    uint32_t page_idx = (uint32_t)(encoded_idx - 1U);
    uint32_t chunk_idx = page_idx / VFSD_TMP_CHUNK_PAGES;
    uint32_t page_in_chunk = page_idx % VFSD_TMP_CHUNK_PAGES;
    return g_tmp_chunks[chunk_idx]
        + (size_t)page_in_chunk * VFSD_TMP_PAGE_SIZE;
}

static uint16_t private_tmp_alloc_page_once(void) {
    for (uint32_t w = 0; w < VFSD_TMP_BITMAP_WORDS; w++) {
        uint64_t bits = g_tmp_page_free_bitmap[w];
        if (bits != 0ULL) {
            uint32_t bit = (uint32_t)__builtin_ctzll(bits);
            g_tmp_page_free_bitmap[w] = bits & ~(1ULL << bit);
            uint32_t page_idx = w * 64U + bit;
            g_tmp_chunk_used[page_idx / VFSD_TMP_CHUNK_PAGES]++;
            return (uint16_t)(page_idx + 1U);
        }
    }
    for (uint32_t c = 0; c < VFSD_TMP_MAX_CHUNKS; c++) {
        if (g_tmp_chunks[c] != NULL) continue;
        uint8_t* chunk = (uint8_t*)vfsd_mmap_anon(VFSD_TMP_CHUNK_BYTES);
        if (!chunk) return 0U;
        g_tmp_chunks[c] = chunk;
        g_tmp_chunk_used[c] = 1U;
        g_tmp_mapped_chunks++;
        uint32_t word = c / 4U;
        uint32_t shift = (c % 4U) * VFSD_TMP_CHUNK_PAGES;
        // Page 0 of the chunk is returned immediately; pages 1..15 are free.
        g_tmp_page_free_bitmap[word] |= (0xFFFEULL << shift);
        return (uint16_t)(c * VFSD_TMP_CHUNK_PAGES + 1U);
    }
    return 0U;
}

static uint16_t private_tmp_alloc_page(void) {
    uint16_t pg = private_tmp_alloc_page_once();
    if (pg != 0U) return pg;
    private_tmp_reap_all_units_orphans();
    return private_tmp_alloc_page_once();
}

static void private_tmp_free_page(uint16_t encoded_idx, uint32_t scrub_bytes) {
    if (encoded_idx == 0U) return;
    uint32_t page_idx = (uint32_t)(encoded_idx - 1U);
    uint32_t c = page_idx / VFSD_TMP_CHUNK_PAGES;
    if (c >= VFSD_TMP_MAX_CHUNKS || !g_tmp_chunks[c]) return;
    uint32_t page_in_chunk = page_idx % VFSD_TMP_CHUNK_PAGES;
    if (scrub_bytes > VFSD_TMP_PAGE_SIZE) scrub_bytes = VFSD_TMP_PAGE_SIZE;
    if (scrub_bytes > 0U) {
        memset(g_tmp_chunks[c] + (size_t)page_in_chunk * VFSD_TMP_PAGE_SIZE,
               0, scrub_bytes);
    }
    if (g_tmp_chunk_used[c] > 0U) g_tmp_chunk_used[c]--;
    if (g_tmp_chunk_used[c] == 0U && g_tmp_mapped_chunks > 1U) {
        uint32_t word = c / 4U;
        uint32_t shift = (c % 4U) * VFSD_TMP_CHUNK_PAGES;
        g_tmp_page_free_bitmap[word] &= ~(0xFFFFULL << shift);
        (void)sys_munmap(g_tmp_chunks[c], VFSD_TMP_CHUNK_BYTES);
        g_tmp_chunks[c] = NULL;
        g_tmp_mapped_chunks--;
    } else {
        g_tmp_page_free_bitmap[page_idx / 64U] |= 1ULL << (page_idx % 64U);
    }
}

static void private_tmp_free_file_pages(VfsTmpNode* file) {
    uint32_t remaining = file->data_length;
    for (uint32_t p = 0; p < file->page_count; p++) {
        uint32_t used = remaining > VFSD_TMP_PAGE_SIZE
            ? VFSD_TMP_PAGE_SIZE : remaining;
        if (file->pages[p] != 0U) {
            private_tmp_free_page(file->pages[p], used);
            file->pages[p] = 0U;
        }
        remaining = remaining > used ? (remaining - used) : 0U;
    }
    file->page_count = 0U;
}

static int private_tmp_write_bytes(VfsTmpNode* file, uint32_t offset,
                                   const uint8_t* src, uint32_t length) {
    if (length == 0U) {
        if (offset > file->data_length) file->data_length = offset;
        return 0;
    }
    uint32_t first_page = offset / VFSD_TMP_PAGE_SIZE;
    uint32_t last_page = (offset + length - 1U) / VFSD_TMP_PAGE_SIZE;
    if (last_page >= VFSD_TMP_FILE_MAX_PAGES) return -1;

    uint32_t newly_count = 0U;
    for (uint32_t p = first_page; p <= last_page; p++) {
        if (file->pages[p] == 0U) {
            uint16_t pg = private_tmp_alloc_page();
            if (pg == 0U) {
                for (uint32_t k = 0; k < newly_count; k++) {
                    uint32_t rp = g_tmp_alloc_scratch[k];
                    private_tmp_free_page(file->pages[rp], 0U);
                    file->pages[rp] = 0U;
                }
                return -1;
            }
            file->pages[p] = pg;
            g_tmp_alloc_scratch[newly_count++] = (uint16_t)p;
        }
    }

    uint32_t done = 0U;
    while (done < length) {
        uint32_t pos = offset + done;
        uint32_t p = pos / VFSD_TMP_PAGE_SIZE;
        uint32_t poff = pos % VFSD_TMP_PAGE_SIZE;
        uint32_t chunk = length - done;
        if (chunk > VFSD_TMP_PAGE_SIZE - poff) {
            chunk = VFSD_TMP_PAGE_SIZE - poff;
        }
        memcpy(private_tmp_page_ptr(file->pages[p]) + poff, src + done, chunk);
        done += chunk;
    }
    if (last_page + 1U > file->page_count) {
        file->page_count = (uint16_t)(last_page + 1U);
    }
    if (offset + length > file->data_length) {
        file->data_length = offset + length;
    }
    return 0;
}

static void private_tmp_read_bytes(const VfsTmpNode* file, uint32_t offset,
                                   uint8_t* dst, uint32_t length) {
    uint32_t done = 0U;
    while (done < length) {
        uint32_t pos = offset + done;
        uint32_t p = pos / VFSD_TMP_PAGE_SIZE;
        uint32_t poff = pos % VFSD_TMP_PAGE_SIZE;
        uint32_t chunk = length - done;
        if (chunk > VFSD_TMP_PAGE_SIZE - poff) {
            chunk = VFSD_TMP_PAGE_SIZE - poff;
        }
        if (p < file->page_count && file->pages[p] != 0U) {
            memcpy(dst + done, private_tmp_page_ptr(file->pages[p]) + poff,
                   chunk);
        } else {
            memset(dst + done, 0, chunk);
        }
        done += chunk;
    }
}

static void private_tmp_release_lock_slot(uint32_t idx) {
    VfsTmpLock* l = &g_tmp_locks[idx];
    if (!l->active) return;
    if (l->unit < INITD_MAX_UNITS && l->slot < VFSD_TMP_SLOTS) {
        VfsTmpUnit* u = g_tmp_units[l->unit];
        if (u && u->nodes[l->slot].present
            && u->nodes[l->slot].generation == l->generation
            && u->nodes[l->slot].lock_count > 0U) {
            u->nodes[l->slot].lock_count--;
        }
    }
    l->active = 0U;
    g_tmp_lock_used_mask &= ~(1ULL << idx);
    if (g_tmp_lock_active > 0U) g_tmp_lock_active--;
}

static void private_tmp_clear_locks(VfsTmpNode* file, uint16_t unit,
                                    uint32_t slot, uint32_t gen) {
    if (g_tmp_lock_active == 0U || file->lock_count == 0U) return;
    uint64_t m = g_tmp_lock_used_mask;
    while (m != 0ULL && file->lock_count > 0U) {
        uint32_t i = (uint32_t)__builtin_ctzll(m);
        m &= m - 1ULL;
        VfsTmpLock* l = &g_tmp_locks[i];
        if (l->active && l->unit == unit && l->slot == slot
            && l->generation == gen) {
            private_tmp_release_lock_slot(i);
        }
    }
}

static void private_tmp_reap_dead_locks(int force) {
    if (!g_system || g_tmp_lock_active == 0U) return;
    uint64_t now_ms = vfsd_uptime_ms();
    if (!force && g_tmp_last_reap_ms != 0ULL && now_ms >= g_tmp_last_reap_ms
        && now_ms - g_tmp_last_reap_ms < VFSD_TMP_LOCK_REAP_INTERVAL_MS) {
        return;
    }
    if (!g_tmp_reap_procs) {
        g_tmp_reap_procs = (NevaProcInfoExV1*)vfsd_mmap_anon(
            VFSD_TMP_REAP_PROC_BYTES);
        if (!g_tmp_reap_procs) return;
    }
    int64_t count = (int64_t)sys_rpc(
        g_system, SYSTEM_RPC_PROC_LIST_EX,
        (uint64_t)(uintptr_t)g_tmp_reap_procs, VFSD_TMP_REAP_PROC_BYTES);
    g_tmp_last_reap_ms = now_ms;
    // Fail safe if the process table snapshot failed or may have truncated.
    if (count <= 0 || (uint64_t)count >= (uint64_t)VFSD_TMP_REAP_PROC_CAP) {
        return;
    }
    uint64_t m = g_tmp_lock_used_mask;
    while (m != 0ULL) {
        uint32_t i = (uint32_t)__builtin_ctzll(m);
        m &= m - 1ULL;
        uint32_t pid = g_tmp_locks[i].owner_pid;
        int alive = (pid == 0U);
        for (int64_t p = 0; p < count && !alive; p++) {
            if (g_tmp_reap_procs[p].pid == pid) alive = 1;
        }
        if (!alive) {
            private_tmp_release_lock_slot(i);
        }
    }
}

static NevaStatus private_tmp_handle_lock(VfsTmpNode* file, uint16_t unit,
                                          uint32_t slot, uint32_t gen,
                                          const NevaServiceInvocation* call) {
    if (call->payload_length != sizeof(VfsdFileLockReqV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VfsdFileLockReqV1* req = (VfsdFileLockReqV1*)(uintptr_t)call->arg0;
    if (req->magic != VFSD_FILE_LOCK_MAGIC
        || req->version != NEVA_FILESYSTEM_ABI_VERSION
        || req->size != sizeof(*req)
        || (req->flags & ~VFSD_FILE_LOCK_FLAG_NONBLOCK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t owner_tgid = vfsd_caller_tgid(call);
    uint64_t start = req->start;
    uint64_t end = (req->length == 0 || req->length > UINT64_MAX - start)
        ? UINT64_MAX : (start + req->length);
    if (req->op == VFSD_FILE_LOCK_UNLOCK) {
        if (g_tmp_lock_active == 0U || file->lock_count == 0U) {
            return NEVA_STATUS_OK;
        }
        uint64_t m = g_tmp_lock_used_mask;
        while (m != 0ULL) {
            uint32_t i = (uint32_t)__builtin_ctzll(m);
            m &= m - 1ULL;
            VfsTmpLock* l = &g_tmp_locks[i];
            if (!l->active || l->unit != unit || l->slot != slot
                || l->generation != gen || l->owner_pid != owner_tgid) {
                continue;
            }
            if (l->end <= start || l->start >= end) continue;
            if (start <= l->start && end >= l->end) {
                private_tmp_release_lock_slot(i);
            } else if (start <= l->start) {
                l->start = end;
            } else if (end >= l->end) {
                l->end = start;
            } else {
                uint64_t old_end = l->end;
                l->end = start;
                uint64_t free_bits = ~g_tmp_lock_used_mask;
                if (free_bits != 0ULL) {
                    uint32_t j = (uint32_t)__builtin_ctzll(free_bits);
                    g_tmp_locks[j] = *l;
                    g_tmp_locks[j].start = end;
                    g_tmp_locks[j].end = old_end;
                    g_tmp_lock_used_mask |= 1ULL << j;
                    g_tmp_lock_active++;
                    file->lock_count++;
                }
            }
        }
        return NEVA_STATUS_OK;
    }
    if (req->op != VFSD_FILE_LOCK_SHARED
        && req->op != VFSD_FILE_LOCK_EXCLUSIVE
        && req->op != VFSD_FILE_LOCK_GETLK) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    // Fast path: no active locks on this file -> O(1), zero scans, zero PROC_LIST_EX.
    if (file->lock_count == 0U) {
        if (req->op == VFSD_FILE_LOCK_GETLK) {
            req->holder_pid = 0U;
            req->holder_op = VFSD_FILE_LOCK_UNLOCK;
            return NEVA_STATUS_OK;
        }
        if (g_tmp_lock_used_mask == ~0ULL) {
            private_tmp_reap_dead_locks(1);
        }
        uint64_t free_bits = ~g_tmp_lock_used_mask;
        if (free_bits == 0ULL) return NEVA_STATUS_LIMIT_REACHED;
        uint32_t idx = (uint32_t)__builtin_ctzll(free_bits);
        g_tmp_locks[idx] = (VfsTmpLock){
            .active = 1U,
            .kind = (uint8_t)req->op,
            .unit = unit,
            .slot = slot,
            .generation = gen,
            .owner_pid = owner_tgid,
            .start = start,
            .end = end,
        };
        g_tmp_lock_used_mask |= 1ULL << idx;
        g_tmp_lock_active++;
        file->lock_count++;
        return NEVA_STATUS_OK;
    }

    uint8_t want_excl = (req->op == VFSD_FILE_LOCK_EXCLUSIVE)
        || (req->op == VFSD_FILE_LOCK_GETLK
            && req->holder_op == VFSD_FILE_LOCK_EXCLUSIVE);
    int reaped = 0;
    int same_idx = -1;
    uint32_t seen = 0U;
    uint32_t target_count = file->lock_count;
    uint64_t m = g_tmp_lock_used_mask;
    while (m != 0ULL && seen < target_count) {
        uint32_t i = (uint32_t)__builtin_ctzll(m);
        m &= m - 1ULL;
        VfsTmpLock* l = &g_tmp_locks[i];
        if (!l->active || l->unit != unit || l->slot != slot
            || l->generation != gen) {
            continue;
        }
        seen++;
        if (l->owner_pid == owner_tgid) {
            if (same_idx < 0 && l->start == start && l->end == end) {
                same_idx = (int)i;
            }
            continue;
        }
        if (l->end <= start || l->start >= end) continue;
        if (want_excl || l->kind == VFSD_FILE_LOCK_EXCLUSIVE) {
            if (!reaped) {
                reaped = 1;
                private_tmp_reap_dead_locks(0);
                if (!l->active) {
                    continue;
                }
            }
            req->holder_pid = l->owner_pid;
            req->holder_op = l->kind;
            return req->op == VFSD_FILE_LOCK_GETLK
                ? NEVA_STATUS_OK : NEVA_STATUS_WOULD_BLOCK;
        }
    }
    if (req->op == VFSD_FILE_LOCK_GETLK) {
        req->holder_pid = 0U;
        req->holder_op = VFSD_FILE_LOCK_UNLOCK;
        return NEVA_STATUS_OK;
    }
    if (same_idx >= 0) {
        g_tmp_locks[same_idx].kind = (uint8_t)req->op;
        return NEVA_STATUS_OK;
    }
    if (g_tmp_lock_used_mask == ~0ULL) {
        private_tmp_reap_dead_locks(1);
    }
    uint64_t free_bits = ~g_tmp_lock_used_mask;
    if (free_bits == 0ULL) return NEVA_STATUS_LIMIT_REACHED;
    uint32_t free_idx = (uint32_t)__builtin_ctzll(free_bits);
    g_tmp_locks[free_idx] = (VfsTmpLock){
        .active = 1U,
        .kind = (uint8_t)req->op,
        .unit = unit,
        .slot = slot,
        .generation = gen,
        .owner_pid = owner_tgid,
        .start = start,
        .end = end,
    };
    g_tmp_lock_used_mask |= 1ULL << free_idx;
    g_tmp_lock_active++;
    file->lock_count++;
    return NEVA_STATUS_OK;
}

uint32_t vfsd_private_tmp_dir_methods(uint32_t rights) {
    uint32_t methods = 0;
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (DIRECTORY_RPC_QUERY - 1U);
    }
    if ((rights & HANDLE_RIGHT_LOOKUP) != 0) {
        methods |= 1U << (DIRECTORY_RPC_LOOKUP - 1U);
    }
    if ((rights & HANDLE_RIGHT_ENUMERATE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_ENUMERATE - 1U);
    }
    if ((rights & HANDLE_RIGHT_CREATE) != 0) {
        methods |= (1U << (DIRECTORY_RPC_CREATE - 1U))
            | (1U << (DIRECTORY_RPC_SYMLINK - 1U));
    }
    if ((rights & HANDLE_RIGHT_REMOVE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_REMOVE - 1U);
    }
    if ((rights & HANDLE_RIGHT_RENAME_LINK) != 0) {
        methods |= 1U << (DIRECTORY_RPC_RENAME - 1U);
    }
    if ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_SET_METADATA - 1U);
    }
    if (methods != 0U) {
        methods |= 1U << (DIRECTORY_RPC_SYNC - 1U);
    }
    return methods;
}

uint32_t vfsd_private_tmp_file_methods_ex(uint8_t kind, uint32_t rights) {
    uint32_t methods = 0;
    if (kind == NEVA_FS_KIND_SYMLINK) {
        if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
            methods |= (1U << (REMOTE_FILE_RPC_QUERY - 1U))
                | (1U << (REMOTE_FILE_RPC_READLINK - 1U))
                | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
        }
        if ((rights & HANDLE_RIGHT_READ_DATA) != 0) {
            methods |= (1U << (REMOTE_FILE_RPC_READLINK - 1U))
                | (1U << (REMOTE_FILE_RPC_SYNC - 1U));
        }
        if ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
            methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
        }
        return methods;
    }
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_QUERY - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if ((rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_READ_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (VFSD_FILE_RPC_LOCK - 1U))
            | (1U << (REMOTE_FILE_RPC_READLINK - 1U));
    }
    if ((rights & HANDLE_RIGHT_WRITE_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_WRITE_AT - 1U))
            | (1U << (REMOTE_FILE_RPC_RESIZE - 1U))
            | (1U << (REMOTE_FILE_RPC_SYNC - 1U))
            | (1U << (VFSD_FILE_RPC_LOCK - 1U));
    }
    if ((rights & HANDLE_RIGHT_METADATA_WRITE) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_SET_METADATA - 1U);
    }
    return methods;
}

uint32_t vfsd_private_tmp_file_methods(uint32_t rights) {
    return vfsd_private_tmp_file_methods_ex(NEVA_FS_KIND_FILE, rights);
}

uint64_t vfsd_private_tmp_file_object_id(uint16_t unit, uint32_t slot,
                                         uint32_t generation) {
    return VFSD_TMP_FILE_TAG
        | (((uint64_t)generation & 0xFFFFFFFFULL) << 24)
        | ((uint64_t)unit * VFSD_TMP_SLOTS + (uint64_t)slot + 1ULL);
}

uint64_t vfsd_private_tmp_dir_object_id(uint16_t unit, uint32_t slot,
                                        uint32_t generation) {
    if (slot == 0U) {
        return VFSD_TMP_DIRECTORY_BASE + (uint64_t)unit + 1U;
    }
    return VFSD_TMP_DIR_TAG
        | (((uint64_t)generation & 0xFFFFFFFFULL) << 24)
        | ((uint64_t)unit * VFSD_TMP_SLOTS + (uint64_t)slot + 1ULL);
}

int vfsd_private_tmp_file_slot(uint64_t object_id, int* slot_out,
                               uint32_t* gen_out) {
    if ((object_id & VFSD_TMP_FILE_TAG_MASK) != VFSD_TMP_FILE_TAG) {
        return -1;
    }
    uint64_t raw_index = object_id & 0xFFFFFFULL;
    uint32_t gen = (uint32_t)((object_id >> 24) & 0xFFFFFFFFULL);
    if (raw_index == 0 || gen == 0
        || raw_index > (uint64_t)INITD_MAX_UNITS * VFSD_TMP_SLOTS) {
        return -1;
    }
    uint64_t index = raw_index - 1U;
    uint32_t slot = (uint32_t)(index % VFSD_TMP_SLOTS);
    if (slot == 0U) return -1;
    if (slot_out) *slot_out = (int)slot;
    if (gen_out) *gen_out = gen;
    return (int)(index / VFSD_TMP_SLOTS);
}

int vfsd_private_tmp_dir_slot(uint64_t object_id, int* slot_out,
                              uint32_t* gen_out) {
    if (object_id > VFSD_TMP_DIRECTORY_BASE
        && object_id <= VFSD_TMP_DIRECTORY_BASE + INITD_MAX_UNITS) {
        if (slot_out) *slot_out = 0;
        if (gen_out) *gen_out = 1U;
        return (int)(object_id - VFSD_TMP_DIRECTORY_BASE - 1U);
    }
    if ((object_id & VFSD_TMP_FILE_TAG_MASK) != VFSD_TMP_DIR_TAG) {
        return -1;
    }
    uint64_t raw_index = object_id & 0xFFFFFFULL;
    uint32_t gen = (uint32_t)((object_id >> 24) & 0xFFFFFFFFULL);
    if (raw_index == 0 || gen == 0
        || raw_index > (uint64_t)INITD_MAX_UNITS * VFSD_TMP_SLOTS) {
        return -1;
    }
    uint64_t index = raw_index - 1U;
    uint32_t slot = (uint32_t)(index % VFSD_TMP_SLOTS);
    if (slot == 0U) return -1;
    if (slot_out) *slot_out = (int)slot;
    if (gen_out) *gen_out = gen;
    return (int)(index / VFSD_TMP_SLOTS);
}

static void private_tmp_destroy_slot(VfsTmpUnit* unit_state, uint16_t unit,
                                     uint32_t slot) {
    VfsTmpNode* node = &unit_state->nodes[slot];
    if (!node->present) return;
    private_tmp_clear_locks(node, unit, slot, node->generation);
    private_tmp_free_file_pages(node);
    uint32_t next_gen = node->generation + 1U;
    if (next_gen == 0U) next_gen = 1U;
    node->present = 0U;
    node->unlinked = 0U;
    node->kind = 0U;
    node->name_length = 0U;
    node->name_hash = 0U;
    node->data_length = 0U;
    node->mode = 0U;
    node->uid = 0U;
    node->gid = 0U;
    node->parent_slot = 0U;
    node->lock_count = 0U;
    node->child_count = 0U;
    node->change_generation = 0U;
    node->mtime_sec = 0ULL;
    node->generation = next_gen;
    if (unit_state->active_count > 1U) unit_state->active_count--;
    while (unit_state->high_water > 1U
           && !unit_state->nodes[unit_state->high_water - 1U].present) {
        unit_state->high_water--;
    }
}

static void private_tmp_reap_orphans(VfsTmpUnit* u, uint16_t unit,
                                     int force_all) {
    if (!u || u->orphan_count == 0U || !g_activation) return;
    uint32_t limit = u->high_water;
    if (limit > VFSD_TMP_SLOTS) limit = VFSD_TMP_SLOTS;
    for (uint32_t slot = 1U; slot < limit && u->orphan_count > 0U; slot++) {
        VfsTmpNode* n = &u->nodes[slot];
        if (!n->present || !n->unlinked) continue;
        uint64_t oid = vfsd_private_tmp_file_object_id(unit, slot, n->generation);
        int64_t refs = (int64_t)sys_rpc(
            g_activation, SERVICE_PORT_RPC_COUNT_REMOTE,
            oid, NEVA_OBJECT_TYPE_REMOTE_FILE);
        if (refs == 0) {
            private_tmp_destroy_slot(u, unit, slot);
            if (u->orphan_count > 0U) u->orphan_count--;
            if (!force_all) return;
        }
    }
}

static void private_tmp_reap_all_units_orphans(void) {
    for (uint16_t u = 0U; u < INITD_MAX_UNITS; u++) {
        if (g_tmp_units[u] && g_tmp_units[u]->orphan_count > 0U) {
            private_tmp_reap_orphans(g_tmp_units[u], u, 1);
        }
    }
}

static void private_tmp_unlink_or_destroy(VfsTmpUnit* unit_state, uint16_t unit,
                                          uint32_t slot) {
    VfsTmpNode* node = &unit_state->nodes[slot];
    if (!node->present || node->unlinked) return;
    VfsTmpNode* parent = &unit_state->nodes[node->parent_slot];
    if (parent->child_count > 0U) parent->child_count--;
    if (node->kind != NEVA_FS_KIND_DIRECTORY && g_activation) {
        uint64_t oid = vfsd_private_tmp_file_object_id(
            unit, slot, node->generation);
        int64_t refs = (int64_t)sys_rpc(
            g_activation, SERVICE_PORT_RPC_COUNT_REMOTE,
            oid, NEVA_OBJECT_TYPE_REMOTE_FILE);
        if (refs > 0) {
            node->unlinked = 1U;
            node->name_length = 0U;
            node->name_hash = 0U;
            node->parent_slot = 0U;
            unit_state->orphan_count++;
            return;
        }
    }
    private_tmp_destroy_slot(unit_state, unit, slot);
}

static int private_tmp_find_child(const VfsTmpUnit* unit_state,
                                  uint16_t parent_slot,
                                  const uint8_t* name, uint16_t name_length,
                                  uint32_t name_hash) {
    if (!unit_state || unit_state->active_count <= 1U) return -1;
    uint32_t limit = unit_state->high_water;
    if (limit > VFSD_TMP_SLOTS) limit = VFSD_TMP_SLOTS;
    for (uint32_t slot = 1U; slot < limit; slot++) {
        const VfsTmpNode* n = &unit_state->nodes[slot];
        if (!n->present || n->unlinked || n->parent_slot != parent_slot
            || n->name_length != name_length || n->name_hash != name_hash
            || !bytes_equal(name, n->name, name_length)) {
            continue;
        }
        return (int)slot;
    }
    return -1;
}

static int private_tmp_alloc_slot(VfsTmpUnit* unit_state, uint16_t unit) {
    private_tmp_reap_orphans(unit_state, unit, 0);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t limit = unit_state->high_water;
        if (limit > VFSD_TMP_SLOTS) limit = VFSD_TMP_SLOTS;
        for (uint32_t slot = 1U; slot < limit; slot++) {
            if (!unit_state->nodes[slot].present) return (int)slot;
        }
        if (limit < VFSD_TMP_SLOTS) return (int)limit;
        if (pass == 0 && unit_state->orphan_count > 0U) {
            private_tmp_reap_orphans(unit_state, unit, 1);
            continue;
        }
        break;
    }
    return -1;
}

static uint32_t private_tmp_mint_node(uint16_t unit, uint32_t slot,
                                      const VfsTmpNode* node,
                                      uint32_t requested_rights) {
    if (node->kind == NEVA_FS_KIND_DIRECTORY) {
        uint32_t methods = vfsd_private_tmp_dir_methods(requested_rights);
        if (!methods) return 0U;
        return vfsd_mint_object(
            NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            vfsd_private_tmp_dir_object_id(unit, slot, node->generation),
            methods);
    }
    uint32_t methods = vfsd_private_tmp_file_methods_ex(
        node->kind, requested_rights);
    if (!methods) return 0U;
    return vfsd_mint_object(
        NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        vfsd_private_tmp_file_object_id(unit, slot, node->generation),
        methods);
}

static int private_tmp_valid_name(const uint8_t* name, uint16_t length) {
    if (!name || length == 0U || length > NEVA_FS_COMPONENT_MAX) return 0;
    for (uint16_t i = 0U; i < length; i++) {
        if (name[i] < 0x20U || name[i] > 0x7EU
            || name[i] == '/' || name[i] == '\\') {
            return 0;
        }
    }
    if ((length == 1U && name[0] == '.')
        || (length == 2U && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    return 1;
}

NevaStatus vfsd_private_tmp_resolve_path(
        uint16_t unit, const VfsComponent* components,
        uint32_t first, uint32_t count, uint32_t requested_rights,
        uint32_t resolve_flags, uint32_t* reply_handle,
        VfsSymlinkHit* sym_out) {
    if (sym_out) sym_out->hit = 0U;
    if (unit >= INITD_MAX_UNITS) return NEVA_STATUS_NOT_FOUND;
    if (first >= count) {
        uint32_t methods = vfsd_private_tmp_dir_methods(requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        *reply_handle = vfsd_mint_object(
            NEVA_OBJECT_TYPE_DIRECTORY, NEVA_DIRECTORY_INTERFACE_ID,
            VFSD_TMP_DIRECTORY_BASE + (uint64_t)unit + 1U, methods);
        return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
    }
    VfsTmpUnit* unit_state = g_tmp_units[unit];
    if (!unit_state) return NEVA_STATUS_NOT_FOUND;

    uint16_t cur_slot = 0U;
    for (uint32_t i = first; i < count; i++) {
        uint32_t hash = vfsd_fnv1a_32(components[i].bytes, components[i].length);
        int child_slot = private_tmp_find_child(
            unit_state, cur_slot, components[i].bytes,
            components[i].length, hash);
        if (child_slot < 0) return NEVA_STATUS_NOT_FOUND;
        const VfsTmpNode* child = &unit_state->nodes[child_slot];
        int is_final = (i + 1U == count);
        if (child->kind == NEVA_FS_KIND_SYMLINK) {
            if (!is_final || (resolve_flags & NEVA_RESOLVE_FLAG_NOFOLLOW) == 0) {
                if (!sym_out || child->data_length == 0U
                    || child->data_length > NEVA_FS_PATH_MAX) {
                    return NEVA_STATUS_INVALID_ARGUMENT;
                }
                private_tmp_read_bytes(
                    child, 0U, (uint8_t*)sym_out->target, child->data_length);
                sym_out->target_len = (uint16_t)child->data_length;
                sym_out->comp_index = i;
                sym_out->hit = 1U;
                *reply_handle = 0U;
                return NEVA_STATUS_OK;
            }
            if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0) {
                return NEVA_STATUS_NOT_FOUND;
            }
            uint32_t methods = vfsd_private_tmp_file_methods_ex(
                NEVA_FS_KIND_SYMLINK, requested_rights);
            if (!methods) return NEVA_STATUS_ACCESS_DENIED;
            *reply_handle = vfsd_mint_object(
                NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
                vfsd_private_tmp_file_object_id(
                    unit, (uint32_t)child_slot, child->generation),
                methods);
            return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
        }
        if (!is_final) {
            if (child->kind != NEVA_FS_KIND_DIRECTORY) {
                return NEVA_STATUS_NOT_FOUND;
            }
            cur_slot = (uint16_t)child_slot;
            continue;
        }
        if ((resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
            && child->kind != NEVA_FS_KIND_DIRECTORY) {
            return NEVA_STATUS_NOT_FOUND;
        }
        uint32_t minted = private_tmp_mint_node(
            unit, (uint32_t)child_slot, child, requested_rights);
        if (!minted) {
            uint32_t methods = child->kind == NEVA_FS_KIND_DIRECTORY
                ? vfsd_private_tmp_dir_methods(requested_rights)
                : vfsd_private_tmp_file_methods_ex(
                      child->kind, requested_rights);
            return methods == 0U ? NEVA_STATUS_ACCESS_DENIED
                                 : NEVA_STATUS_NO_MEMORY;
        }
        *reply_handle = minted;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_FOUND;
}

NevaStatus vfsd_private_tmp_resolve_file(uint16_t unit,
                                         const uint8_t* name,
                                         uint16_t name_length,
                                         uint32_t requested_rights,
                                         uint32_t* reply_handle) {
    VfsComponent comp[1] = { { .bytes = name, .length = name_length } };
    return vfsd_private_tmp_resolve_path(
        unit, comp, 0U, 1U, requested_rights, NEVA_RESOLVE_FLAG_NOFOLLOW,
        reply_handle, NULL);
}

static int private_tmp_mutation(const NevaServiceInvocation* call,
                                NevaFsMutationV1** request,
                                uint8_t** name) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0
        || (*request)->name_length > NEVA_FS_COMPONENT_MAX
        || call->payload_length != sizeof(**request) + (*request)->name_length) {
        return 0;
    }
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    return private_tmp_valid_name(*name, (*request)->name_length);
}

static int private_tmp_symlink_mutation(const NevaServiceInvocation* call,
                                        NevaFsMutationV1** request,
                                        uint8_t** name, uint8_t** target,
                                        uint16_t* target_len_out) {
    if (call->payload_length < sizeof(NevaFsMutationV1)) return 0;
    *request = (NevaFsMutationV1*)(uintptr_t)call->arg0;
    uint64_t target_off = (*request)->reserved[0];
    uint64_t target_len = (*request)->reserved[1];
    if ((*request)->magic != NEVA_MUTATION_MAGIC
        || (*request)->version != NEVA_FILESYSTEM_ABI_VERSION
        || (*request)->size != sizeof(**request)
        || (*request)->kind != NEVA_FS_KIND_SYMLINK
        || (*request)->name_offset != sizeof(**request)
        || (*request)->name_length == 0
        || (*request)->name_length > NEVA_FS_COMPONENT_MAX
        || target_len == 0ULL
        || target_len > NEVA_FS_PATH_MAX
        || target_off != sizeof(**request) + (uint64_t)(*request)->name_length
        || (uint64_t)call->payload_length != target_off + target_len) {
        return 0;
    }
    *name = (uint8_t*)(*request) + (*request)->name_offset;
    *target = (uint8_t*)(*request) + (size_t)target_off;
    if (!private_tmp_valid_name(*name, (*request)->name_length)) return 0;
    for (uint16_t i = 0U; i < (uint16_t)target_len; i++) {
        if ((*target)[i] == 0U) return 0;
    }
    *target_len_out = (uint16_t)target_len;
    return 1;
}

static int private_tmp_valid_metadata(const NevaServiceInvocation* call,
                                      const NevaFileMetadataV1** meta_out) {
    if (call->payload_length != sizeof(NevaFileMetadataV1)) return 0;
    const NevaFileMetadataV1* meta =
        (const NevaFileMetadataV1*)(uintptr_t)call->arg0;
    if (meta->magic != NEVA_FILE_METADATA_MAGIC
        || meta->version != NEVA_FILESYSTEM_ABI_VERSION
        || meta->size != sizeof(*meta)
        || meta->fields == 0
        || (meta->fields & ~NEVA_METADATA_FIELDS_MASK) != 0
        || ((meta->fields & NEVA_METADATA_FIELD_MTIME) == 0 && meta->mtime_sec != 0)
        || ((meta->fields & NEVA_METADATA_FIELD_UID) == 0 && meta->owner_uid != 0)
        || ((meta->fields & NEVA_METADATA_FIELD_GID) == 0 && meta->owner_gid != 0)) {
        return 0;
    }
    if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0
        && (meta->mode & ~0777U) != 0) {
        return 0;
    }
    if ((meta->fields & NEVA_METADATA_FIELD_MODE) == 0 && meta->mode != 0) {
        return 0;
    }
    if (((meta->fields & NEVA_METADATA_FIELD_UID) != 0 && meta->owner_uid > UINT16_MAX)
        || ((meta->fields & NEVA_METADATA_FIELD_GID) != 0 && meta->owner_gid > UINT16_MAX)) {
        return 0;
    }
    *meta_out = meta;
    return 1;
}

static NevaStatus private_tmp_resolve_mutation_owner(
        const NevaServiceInvocation* call, const NevaFsMutationV1* request,
        uint16_t* uid_out, uint16_t* gid_out) {
    uint16_t owner_uid = call->caller_euid;
    uint16_t owner_gid = call->caller_egid;
    if ((request->flags & NEVA_MUTATION_FLAG_SET_OWNER) != 0) {
        if (call->caller_euid != 0U
            && (request->owner_uid != call->caller_euid
                || request->owner_gid != call->caller_egid)) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        owner_uid = request->owner_uid;
        owner_gid = request->owner_gid;
    }
    *uid_out = owner_uid;
    *gid_out = owner_gid;
    return NEVA_STATUS_OK;
}

static NevaStatus private_tmp_check_metadata_dac(
        const NevaServiceInvocation* call, const VfsTmpNode* node,
        const NevaFileMetadataV1* meta) {
    if (call->caller_euid != 0U) {
        if (node->uid != call->caller_euid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_UID) != 0
            && meta->owner_uid != node->uid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_GID) != 0
            && meta->owner_gid != node->gid
            && meta->owner_gid != call->caller_egid) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
    }
    return NEVA_STATUS_OK;
}

NevaStatus vfsd_serve_private_tmp_directory(
        const NevaServiceInvocation* call, uint32_t* reply_handle) {
    int dir_slot = 0;
    uint32_t dir_gen_expected = 1U;
    int unit = vfsd_private_tmp_dir_slot(
        call->object_id, &dir_slot, &dir_gen_expected);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp) {
        return NEVA_STATUS_STALE;
    }
    VfsTmpUnit* unit_state = g_tmp_units[unit];
    VfsTmpNode* dir_node = NULL;
    if (dir_slot == 0) {
        if (unit_state) dir_node = &unit_state->nodes[0];
    } else {
        if (!unit_state) return NEVA_STATUS_STALE;
        VfsTmpNode* cand = &unit_state->nodes[dir_slot];
        if (!cand->present || cand->unlinked
            || cand->kind != NEVA_FS_KIND_DIRECTORY
            || cand->generation != dir_gen_expected) {
            return NEVA_STATUS_STALE;
        }
        dir_node = cand;
    }

    if (call->method == DIRECTORY_RPC_SYNC) {
        return call->payload_length == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        NevaDirectoryInfoV1* info =
            (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + (uint64_t)unit + 1U,
            .object_id = call->object_id,
            .object_generation = dir_node ? dir_node->generation : 1U,
            .directory_generation = dir_node ? dir_node->change_generation : 1U,
            .rights = VFSD_WRITABLE_RIGHTS,
            .flags = NEVA_DIRECTORY_INFO_FLAG_HAS_MODE
                | NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER,
            .mode = dir_node ? (dir_node->mode & 0777U) : 0777U,
            .uid = dir_node ? dir_node->uid : 0U,
            .gid = dir_node ? dir_node->gid : 0U,
            .mtime_sec = dir_node ? dir_node->mtime_sec : 0ULL,
            .ctime_sec = dir_node ? dir_node->mtime_sec : 0ULL,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_SET_METADATA) {
        const NevaFileMetadataV1* meta = NULL;
        if (!private_tmp_valid_metadata(call, &meta)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (!unit_state) {
            unit_state = private_tmp_get_or_alloc_unit((uint16_t)unit);
            if (!unit_state) return NEVA_STATUS_NO_MEMORY;
            dir_node = &unit_state->nodes[0];
        }
        if (meta->expected_change_generation != 0
            && meta->expected_change_generation != dir_node->change_generation) {
            return NEVA_STATUS_STALE;
        }
        NevaStatus dac = private_tmp_check_metadata_dac(call, dir_node, meta);
        if (dac != NEVA_STATUS_OK) return dac;
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            dir_node->mode = (uint16_t)(meta->mode & 0777U);
        }
        if ((meta->fields & NEVA_METADATA_FIELD_UID) != 0) {
            dir_node->uid = (uint16_t)meta->owner_uid;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_GID) != 0) {
            dir_node->gid = (uint16_t)meta->owner_gid;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MTIME) != 0) {
            dir_node->mtime_sec = meta->mtime_sec;
        }
        dir_node->change_generation++;
        if (dir_node->change_generation == 0U) dir_node->change_generation = 1U;
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_ENUMERATE) {
        if (call->payload_length != sizeof(NevaDirectoryEnumerateV1)
            || !call->handle) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaDirectoryEnumerateV1* request =
            (NevaDirectoryEnumerateV1*)(uintptr_t)call->arg0;
        if (request->magic != NEVA_DIRECTORY_ENUM_MAGIC
            || request->version != NEVA_FILESYSTEM_ABI_VERSION
            || request->size != sizeof(*request)
            || request->entry_capacity == 0
            || request->entry_capacity > NEVA_FS_ENUM_MAX
            || request->data_offset > VFSD_TMP_IO_MAX
            || request->data_length > VFSD_TMP_IO_MAX - request->data_offset
            || (uint32_t)request->entry_capacity * sizeof(NevaDirectoryEntryV1)
                   > request->data_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaStatus shm_status = vfsd_shm_validate(
            call->handle, request->data_offset, request->data_length, 1);
        if (shm_status != NEVA_STATUS_OK) return shm_status;
        if (!unit_state || unit_state->active_count <= 1U) {
            request->entry_count = 0U;
            request->cookie = 0ULL;
            return NEVA_STATUS_OK;
        }
        uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
        if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
        uint8_t* output = mapping + request->data_offset;
        uint32_t count = 0U;
        uint32_t name_cursor = request->entry_capacity
            * (uint32_t)sizeof(NevaDirectoryEntryV1);
        uint32_t start_slot = (request->flags & NEVA_ENUM_FLAG_RESTART)
            ? 1U : (uint32_t)request->cookie;
        if (start_slot < 1U) start_slot = 1U;
        uint32_t limit = unit_state->high_water;
        if (limit > VFSD_TMP_SLOTS) limit = VFSD_TMP_SLOTS;
        uint64_t next_cookie = 0ULL;
        for (uint32_t s = start_slot; s < limit; s++) {
            const VfsTmpNode* n = &unit_state->nodes[s];
            if (!n->present || n->unlinked
                || n->parent_slot != (uint16_t)dir_slot) {
                continue;
            }
            if (count >= request->entry_capacity
                || name_cursor + n->name_length > request->data_length) {
                next_cookie = (uint64_t)s;
                break;
            }
            int is_dir = (n->kind == NEVA_FS_KIND_DIRECTORY);
            NevaDirectoryEntryV1* entry =
                &((NevaDirectoryEntryV1*)output)[count++];
            *entry = (NevaDirectoryEntryV1){
                .object_id = is_dir
                    ? vfsd_private_tmp_dir_object_id(
                          (uint16_t)unit, s, n->generation)
                    : vfsd_private_tmp_file_object_id(
                          (uint16_t)unit, s, n->generation),
                .object_generation = n->generation,
                .kind = n->kind,
                .name_length = n->name_length,
                .name_offset = request->data_offset + name_cursor,
                .rights = is_dir
                    ? (HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE)
                    : (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ),
                .byte_size = is_dir ? 0ULL : (uint64_t)n->data_length,
                .cookie = (uint64_t)(s + 1U),
            };
            memcpy(output + name_cursor, n->name, n->name_length);
            name_cursor += n->name_length;
        }
        request->entry_count = (uint16_t)count;
        request->cookie = next_cookie;
        if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_LOOKUP) {
        if (call->payload_length < sizeof(NevaFsResolveV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaFsResolveV1* request = (NevaFsResolveV1*)(uintptr_t)call->arg0;
        if (request->magic != NEVA_RESOLVE_MAGIC
            || request->version != NEVA_FILESYSTEM_ABI_VERSION
            || request->size != sizeof(*request)
            || request->path_offset != sizeof(*request)
            || request->path_length == 0
            || request->path_length > NEVA_FS_COMPONENT_MAX
            || call->payload_length != sizeof(*request) + request->path_length) {
            return NEVA_STATUS_NOT_FOUND;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!unit_state) return NEVA_STATUS_NOT_FOUND;
        const uint8_t* nm = (const uint8_t*)request + request->path_offset;
        uint32_t hash = vfsd_fnv1a_32(nm, request->path_length);
        int child_slot = private_tmp_find_child(
            unit_state, (uint16_t)dir_slot, nm, request->path_length, hash);
        if (child_slot < 0) return NEVA_STATUS_NOT_FOUND;
        const VfsTmpNode* child = &unit_state->nodes[child_slot];
        if ((request->resolve_flags & NEVA_RESOLVE_FLAG_DIRECTORY) != 0
            && child->kind != NEVA_FS_KIND_DIRECTORY) {
            return NEVA_STATUS_NOT_FOUND;
        }
        uint32_t minted = private_tmp_mint_node(
            (uint16_t)unit, (uint32_t)child_slot, child,
            request->requested_rights);
        if (!minted) {
            uint32_t methods = child->kind == NEVA_FS_KIND_DIRECTORY
                ? vfsd_private_tmp_dir_methods(request->requested_rights)
                : vfsd_private_tmp_file_methods_ex(
                      child->kind, request->requested_rights);
            return methods == 0U ? NEVA_STATUS_ACCESS_DENIED
                                 : NEVA_STATUS_NO_MEMORY;
        }
        *reply_handle = minted;
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_SYMLINK) {
        NevaFsMutationV1* request = NULL;
        uint8_t* name = NULL;
        uint8_t* target = NULL;
        uint16_t target_len = 0U;
        if (!private_tmp_symlink_mutation(
                call, &request, &name, &target, &target_len)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint16_t owner_uid = 0U;
        uint16_t owner_gid = 0U;
        NevaStatus owner_status = private_tmp_resolve_mutation_owner(
            call, request, &owner_uid, &owner_gid);
        if (owner_status != NEVA_STATUS_OK) return owner_status;
        if (!unit_state) {
            unit_state = private_tmp_get_or_alloc_unit((uint16_t)unit);
            if (!unit_state) return NEVA_STATUS_NO_MEMORY;
            dir_node = &unit_state->nodes[0];
        }
        if (request->expected_directory_generation != 0
            && request->expected_directory_generation
                   != dir_node->change_generation) {
            return NEVA_STATUS_STALE;
        }
        uint32_t name_hash = vfsd_fnv1a_32(name, request->name_length);
        if (private_tmp_find_child(unit_state, (uint16_t)dir_slot, name,
                                   request->name_length, name_hash) >= 0) {
            return NEVA_STATUS_ALREADY_EXISTS;
        }
        int free_slot = private_tmp_alloc_slot(unit_state, (uint16_t)unit);
        if (free_slot < 0) return NEVA_STATUS_LIMIT_REACHED;
        VfsTmpNode* sym = &unit_state->nodes[free_slot];
        uint32_t next_gen = sym->generation + 1U;
        if (next_gen == 0U) next_gen = 1U;
        sym->data_length = 0U;
        sym->page_count = 0U;
        if (private_tmp_write_bytes(sym, 0U, target, target_len) < 0) {
            return NEVA_STATUS_NO_MEMORY;
        }
        uint32_t minted = 0U;
        if (request->requested_rights != 0U) {
            uint32_t methods = vfsd_private_tmp_file_methods_ex(
                NEVA_FS_KIND_SYMLINK, request->requested_rights);
            if (!methods) {
                private_tmp_free_file_pages(sym);
                sym->data_length = 0U;
                return NEVA_STATUS_ACCESS_DENIED;
            }
            minted = vfsd_mint_object(
                NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
                vfsd_private_tmp_file_object_id(
                    (uint16_t)unit, (uint32_t)free_slot, next_gen),
                methods);
            if (!minted) {
                private_tmp_free_file_pages(sym);
                sym->data_length = 0U;
                return NEVA_STATUS_NO_MEMORY;
            }
        }
        uint64_t now = vfsd_now_sec();
        sym->generation = next_gen;
        sym->present = 1U;
        sym->unlinked = 0U;
        sym->kind = NEVA_FS_KIND_SYMLINK;
        sym->parent_slot = (uint16_t)dir_slot;
        sym->name_length = (uint8_t)request->name_length;
        sym->name_hash = name_hash;
        sym->lock_count = 0U;
        sym->child_count = 0U;
        sym->change_generation = 1U;
        sym->mtime_sec = now;
        sym->mode = request->mode ? (uint16_t)(request->mode & 0777U) : 0777U;
        sym->uid = owner_uid;
        sym->gid = owner_gid;
        memcpy(sym->name, name, request->name_length);
        unit_state->active_count++;
        if ((uint32_t)free_slot + 1U > unit_state->high_water) {
            unit_state->high_water = (uint16_t)(free_slot + 1U);
        }
        dir_node->child_count++;
        dir_node->mtime_sec = now;
        dir_node->change_generation++;
        if (dir_node->change_generation == 0U) dir_node->change_generation = 1U;
        *reply_handle = minted;
        return NEVA_STATUS_OK;
    }
    if (call->method == DIRECTORY_RPC_RENAME) {
        int dst_slot = dir_slot;
        uint32_t dst_gen_expected = dir_gen_expected;
        if (call->handle != NEVA_INVALID_HANDLE) {
            NevaRemoteObjectInfoV2 remote = { 0 };
            NevaStatus q = (NevaStatus)(int64_t)sys_rpc5(
                g_activation, SERVICE_PORT_RPC_VERIFY_REMOTE,
                call->handle, (uint64_t)(uintptr_t)&remote, sizeof(remote));
            (void)sys_handle_close(call->handle);
            if (q != NEVA_STATUS_OK
                || remote.magic != NEVA_REMOTE_INFO_MAGIC
                || remote.version != NEVA_SERVICE_ABI_VERSION
                || remote.size != sizeof(remote)
                || remote.object_type != NEVA_OBJECT_TYPE_DIRECTORY
                || remote.interface_id != NEVA_DIRECTORY_INTERFACE_ID
                || (remote.rights & (1U << (DIRECTORY_RPC_RENAME - 1U))) == 0) {
                return NEVA_STATUS_BAD_HANDLE;
            }
            int dst_unit = vfsd_private_tmp_dir_slot(
                remote.object_id, &dst_slot, &dst_gen_expected);
            if (dst_unit != unit) return NEVA_STATUS_BAD_HANDLE;
        }
        if (call->payload_length < sizeof(NevaFsRenameV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaFsRenameV1* request = (NevaFsRenameV1*)(uintptr_t)call->arg0;
        if (request->magic != NEVA_RENAME_MAGIC
            || request->version != NEVA_FILESYSTEM_ABI_VERSION
            || request->size != sizeof(*request)
            || request->source_name_length == 0
            || request->source_name_length > NEVA_FS_COMPONENT_MAX
            || request->target_name_length == 0
            || request->target_name_length > NEVA_FS_COMPONENT_MAX
            || request->source_name_offset != sizeof(*request)
            || request->target_name_offset
                   != sizeof(*request) + request->source_name_length
            || call->payload_length != request->target_name_offset
                   + request->target_name_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        const uint8_t* source = (const uint8_t*)request + request->source_name_offset;
        const uint8_t* target = (const uint8_t*)request + request->target_name_offset;
        if (!private_tmp_valid_name(source, request->source_name_length)
            || !private_tmp_valid_name(target, request->target_name_length)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (!unit_state) return NEVA_STATUS_NOT_FOUND;
        VfsTmpNode* dst_dir = &unit_state->nodes[dst_slot];
        if (!dst_dir->present || dst_dir->unlinked
            || dst_dir->kind != NEVA_FS_KIND_DIRECTORY
            || (dst_slot != 0 && dst_dir->generation != dst_gen_expected)) {
            return NEVA_STATUS_STALE;
        }
        if ((request->source_generation != 0
             && request->source_generation != dir_node->change_generation)
            || (request->target_generation != 0
                && request->target_generation != dst_dir->change_generation)) {
            return NEVA_STATUS_STALE;
        }
        uint32_t src_hash = vfsd_fnv1a_32(source, request->source_name_length);
        int src_slot = private_tmp_find_child(
            unit_state, (uint16_t)dir_slot, source,
            request->source_name_length, src_hash);
        if (src_slot < 0) return NEVA_STATUS_NOT_FOUND;
        uint32_t dst_hash = vfsd_fnv1a_32(target, request->target_name_length);
        int existing_dst = private_tmp_find_child(
            unit_state, (uint16_t)dst_slot, target,
            request->target_name_length, dst_hash);
        if (existing_dst == src_slot) return NEVA_STATUS_OK;

        VfsTmpNode* src_node = &unit_state->nodes[src_slot];
        int src_is_dir = (src_node->kind == NEVA_FS_KIND_DIRECTORY);
        if (existing_dst >= 0) {
            VfsTmpNode* old_dst = &unit_state->nodes[existing_dst];
            int dst_is_dir = (old_dst->kind == NEVA_FS_KIND_DIRECTORY);
            if (src_is_dir != dst_is_dir) return NEVA_STATUS_BAD_STATE;
            if (dst_is_dir && old_dst->child_count > 0U) {
                return NEVA_STATUS_BUSY;
            }
        }
        if (src_is_dir) {
            uint16_t walk = (uint16_t)dst_slot;
            for (uint32_t step = 0U; step < VFSD_TMP_SLOTS; step++) {
                if (walk == (uint16_t)src_slot) {
                    return NEVA_STATUS_INVALID_ARGUMENT;
                }
                if (walk == 0U) break;
                walk = unit_state->nodes[walk].parent_slot;
            }
        }
        if (existing_dst >= 0) {
            private_tmp_unlink_or_destroy(
                unit_state, (uint16_t)unit, (uint32_t)existing_dst);
        }
        if (dst_slot != dir_slot) {
            if (dir_node->child_count > 0U) dir_node->child_count--;
            dst_dir->child_count++;
            src_node->parent_slot = (uint16_t)dst_slot;
        }
        src_node->name_length = (uint8_t)request->target_name_length;
        src_node->name_hash = dst_hash;
        memcpy(src_node->name, target, request->target_name_length);
        uint64_t now = vfsd_now_sec();
        dir_node->mtime_sec = now;
        dir_node->change_generation++;
        if (dir_node->change_generation == 0U) dir_node->change_generation = 1U;
        if (dst_dir != dir_node) {
            dst_dir->mtime_sec = now;
            dst_dir->change_generation++;
            if (dst_dir->change_generation == 0U) dst_dir->change_generation = 1U;
        }
        private_tmp_reap_orphans(unit_state, (uint16_t)unit, 0);
        return NEVA_STATUS_OK;
    }

    NevaFsMutationV1* request;
    uint8_t* name;
    if ((call->method != DIRECTORY_RPC_CREATE
         && call->method != DIRECTORY_RPC_REMOVE)
        || !private_tmp_mutation(call, &request, &name)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    uint32_t name_hash = vfsd_fnv1a_32(name, request->name_length);
    if (call->method == DIRECTORY_RPC_CREATE) {
        if (request->kind != NEVA_FS_KIND_FILE
            && request->kind != NEVA_FS_KIND_DIRECTORY) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint16_t owner_uid = 0U;
        uint16_t owner_gid = 0U;
        NevaStatus owner_status = private_tmp_resolve_mutation_owner(
            call, request, &owner_uid, &owner_gid);
        if (owner_status != NEVA_STATUS_OK) return owner_status;
        int is_dir = (request->kind == NEVA_FS_KIND_DIRECTORY);
        uint32_t methods = is_dir
            ? vfsd_private_tmp_dir_methods(request->requested_rights)
            : vfsd_private_tmp_file_methods_ex(
                  NEVA_FS_KIND_FILE, request->requested_rights);
        if (request->requested_rights != 0U && !methods) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!unit_state) {
            unit_state = private_tmp_get_or_alloc_unit((uint16_t)unit);
            if (!unit_state) return NEVA_STATUS_NO_MEMORY;
            dir_node = &unit_state->nodes[0];
        }
        if (request->expected_directory_generation != 0
            && request->expected_directory_generation
                   != dir_node->change_generation) {
            return NEVA_STATUS_STALE;
        }
        if (private_tmp_find_child(unit_state, (uint16_t)dir_slot, name,
                                   request->name_length, name_hash) >= 0) {
            return NEVA_STATUS_ALREADY_EXISTS;
        }
        int free_slot = private_tmp_alloc_slot(unit_state, (uint16_t)unit);
        if (free_slot < 0) return NEVA_STATUS_LIMIT_REACHED;
        VfsTmpNode* created = &unit_state->nodes[free_slot];
        uint32_t next_gen = created->generation + 1U;
        if (next_gen == 0U) next_gen = 1U;
        uint32_t minted = 0U;
        if (request->requested_rights != 0U) {
            minted = vfsd_mint_object(
                is_dir ? NEVA_OBJECT_TYPE_DIRECTORY
                       : NEVA_OBJECT_TYPE_REMOTE_FILE,
                is_dir ? NEVA_DIRECTORY_INTERFACE_ID : NEVA_FILE_INTERFACE_ID,
                is_dir
                    ? vfsd_private_tmp_dir_object_id(
                          (uint16_t)unit, (uint32_t)free_slot, next_gen)
                    : vfsd_private_tmp_file_object_id(
                          (uint16_t)unit, (uint32_t)free_slot, next_gen),
                methods);
            if (!minted) return NEVA_STATUS_NO_MEMORY;
        }
        uint64_t now = vfsd_now_sec();
        created->generation = next_gen;
        created->present = 1U;
        created->unlinked = 0U;
        created->kind = (uint8_t)request->kind;
        created->parent_slot = (uint16_t)dir_slot;
        created->name_length = (uint8_t)request->name_length;
        created->name_hash = name_hash;
        created->data_length = 0U;
        created->page_count = 0U;
        created->lock_count = 0U;
        created->child_count = 0U;
        created->change_generation = 1U;
        created->mtime_sec = now;
        created->mode = request->mode
            ? (uint16_t)(request->mode & 0777U)
            : (is_dir ? 0755U : 0600U);
        created->uid = owner_uid;
        created->gid = owner_gid;
        memcpy(created->name, name, request->name_length);
        unit_state->active_count++;
        if ((uint32_t)free_slot + 1U > unit_state->high_water) {
            unit_state->high_water = (uint16_t)(free_slot + 1U);
        }
        dir_node->child_count++;
        dir_node->mtime_sec = now;
        dir_node->change_generation++;
        if (dir_node->change_generation == 0U) dir_node->change_generation = 1U;
        *reply_handle = minted;
        return NEVA_STATUS_OK;
    }

    if (!unit_state) return NEVA_STATUS_NOT_FOUND;
    if (request->expected_directory_generation != 0
        && request->expected_directory_generation != dir_node->change_generation) {
        return NEVA_STATUS_STALE;
    }
    int slot = private_tmp_find_child(
        unit_state, (uint16_t)dir_slot, name, request->name_length, name_hash);
    if (slot < 0) return NEVA_STATUS_NOT_FOUND;
    VfsTmpNode* target_node = &unit_state->nodes[slot];
    if (request->kind == NEVA_FS_KIND_DIRECTORY) {
        if (target_node->kind != NEVA_FS_KIND_DIRECTORY) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (target_node->child_count > 0U) {
            return NEVA_STATUS_BUSY;
        }
    } else if (request->kind == NEVA_FS_KIND_FILE
               || request->kind == NEVA_FS_KIND_SYMLINK) {
        if (target_node->kind == NEVA_FS_KIND_DIRECTORY) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->kind != 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    private_tmp_unlink_or_destroy(unit_state, (uint16_t)unit, (uint32_t)slot);
    dir_node->mtime_sec = vfsd_now_sec();
    dir_node->change_generation++;
    if (dir_node->change_generation == 0U) dir_node->change_generation = 1U;
    private_tmp_reap_orphans(unit_state, (uint16_t)unit, 0);
    return NEVA_STATUS_OK;
}

int64_t vfsd_serve_private_tmp_file(const NevaServiceInvocation* call) {
    int slot = 0;
    uint32_t gen = 0;
    int unit = vfsd_private_tmp_file_slot(call->object_id, &slot, &gen);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp
        || !g_tmp_units[unit]) {
        return NEVA_STATUS_STALE;
    }
    VfsTmpNode* temporary = &g_tmp_units[unit]->nodes[slot];
    if (!temporary->present || temporary->generation != gen
        || temporary->kind == NEVA_FS_KIND_DIRECTORY) {
        return NEVA_STATUS_STALE;
    }
    int is_symlink = (temporary->kind == NEVA_FS_KIND_SYMLINK);
    if (call->method == REMOTE_FILE_RPC_READLINK) {
        if (!is_symlink) return NEVA_STATUS_INVALID_ARGUMENT;
        uint32_t copy_len = temporary->data_length < call->payload_length
            ? temporary->data_length : call->payload_length;
        if (copy_len > 0U && call->arg0 == 0ULL) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (copy_len > 0U) {
            private_tmp_read_bytes(
                temporary, 0U, (uint8_t*)(uintptr_t)call->arg0, copy_len);
        }
        return (int64_t)copy_len;
    }
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        uint32_t perms = temporary->mode
            ? (temporary->mode & 0777U) : (is_symlink ? 0777U : 0600U);
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + (uint64_t)unit + 1U,
            .object_id = call->object_id,
            .object_generation = temporary->generation,
            .rights = is_symlink
                ? (HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA)
                : (HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
                   | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE),
            .byte_size = temporary->data_length,
            .change_generation = temporary->change_generation,
            .mode = (is_symlink ? VFSD_S_IFLNK : VFSD_S_IFREG) | perms,
            .uid = temporary->uid,
            .gid = temporary->gid,
            .link_count = temporary->unlinked ? 0U : 1U,
            .flags = is_symlink ? NEVA_FILE_FLAG_SYMLINK : 0U,
            .mtime_sec = (uint32_t)temporary->mtime_sec,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA) {
        const NevaFileMetadataV1* meta = NULL;
        if (!private_tmp_valid_metadata(call, &meta)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (meta->expected_change_generation != 0
            && meta->expected_change_generation != temporary->change_generation) {
            return NEVA_STATUS_STALE;
        }
        NevaStatus dac = private_tmp_check_metadata_dac(call, temporary, meta);
        if (dac != NEVA_STATUS_OK) return dac;
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            temporary->mode = (uint16_t)(meta->mode & 0777U);
        }
        if ((meta->fields & NEVA_METADATA_FIELD_UID) != 0) {
            temporary->uid = (uint16_t)meta->owner_uid;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_GID) != 0) {
            temporary->gid = (uint16_t)meta->owner_gid;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MTIME) != 0) {
            temporary->mtime_sec = meta->mtime_sec;
        }
        temporary->change_generation++;
        if (temporary->change_generation == 0U) temporary->change_generation = 1U;
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
        return NEVA_STATUS_OK;
    }
    if (is_symlink) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (call->method == REMOTE_FILE_RPC_RESIZE
        && call->payload_length == sizeof(NevaFileResizeV1)) {
        NevaFileResizeV1* resize = (NevaFileResizeV1*)(uintptr_t)call->arg0;
        if (resize->magic != NEVA_FILE_RESIZE_MAGIC
            || resize->version != NEVA_FILESYSTEM_ABI_VERSION
            || resize->size != sizeof(*resize)
            || resize->byte_size > VFSD_TMP_DATA_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t new_size = (uint32_t)resize->byte_size;
        uint32_t old_size = temporary->data_length;
        if (new_size < old_size) {
            uint32_t keep_pages = (new_size + VFSD_TMP_PAGE_SIZE - 1U)
                / VFSD_TMP_PAGE_SIZE;
            for (uint32_t p = keep_pages; p < temporary->page_count; p++) {
                if (temporary->pages[p] != 0U) {
                    uint32_t page_base = p * VFSD_TMP_PAGE_SIZE;
                    uint32_t used = old_size > page_base
                        ? (old_size - page_base) : 0U;
                    if (used > VFSD_TMP_PAGE_SIZE) used = VFSD_TMP_PAGE_SIZE;
                    private_tmp_free_page(temporary->pages[p], used);
                    temporary->pages[p] = 0U;
                }
            }
            if (keep_pages < temporary->page_count) {
                temporary->page_count = (uint16_t)keep_pages;
            }
            uint32_t tail_off = new_size % VFSD_TMP_PAGE_SIZE;
            if (tail_off != 0U) {
                uint32_t last_p = new_size / VFSD_TMP_PAGE_SIZE;
                if (last_p < temporary->page_count
                    && temporary->pages[last_p] != 0U) {
                    uint32_t page_base = last_p * VFSD_TMP_PAGE_SIZE;
                    uint32_t old_in_page = old_size > page_base
                        ? (old_size - page_base) : 0U;
                    if (old_in_page > VFSD_TMP_PAGE_SIZE) {
                        old_in_page = VFSD_TMP_PAGE_SIZE;
                    }
                    if (old_in_page > tail_off) {
                        memset(private_tmp_page_ptr(temporary->pages[last_p])
                                   + tail_off,
                               0, old_in_page - tail_off);
                    }
                }
            }
        }
        temporary->data_length = new_size;
        temporary->mtime_sec = vfsd_now_sec();
        temporary->change_generation++;
        if (temporary->change_generation == 0U) temporary->change_generation = 1U;
        return NEVA_STATUS_OK;
    }
    if (call->method == VFSD_FILE_RPC_LOCK) {
        return private_tmp_handle_lock(
            temporary, (uint16_t)unit, (uint32_t)slot, gen, call);
    }
    if ((call->method != REMOTE_FILE_RPC_READ_AT
         && call->method != REMOTE_FILE_RPC_WRITE_AT)
        || call->payload_length < sizeof(NevaFileIoV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaFileIoV1* io = (NevaFileIoV1*)(uintptr_t)call->arg0;
    int is_write = (call->method == REMOTE_FILE_RPC_WRITE_AT);
    int is_inline = (call->handle == NEVA_INVALID_HANDLE
                     && io->flags == VFSD_FILE_IO_FLAG_INLINE);
    uint64_t ceiling = is_write ? VFSD_TMP_DATA_MAX : temporary->data_length;
    if (io->magic != NEVA_FILE_IO_MAGIC
        || io->version != NEVA_FILESYSTEM_ABI_VERSION
        || io->size != sizeof(*io) || io->reserved != 0
        || io->offset > ceiling || io->data_length > ceiling - io->offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (is_inline) {
        if (io->data_region_handle != 0U
            || io->data_offset != sizeof(NevaFileIoV1)
            || io->data_length > VFSD_FILE_IO_INLINE_MAX
            || call->payload_length != sizeof(NevaFileIoV1) + io->data_length) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint8_t* inline_buf = (uint8_t*)io + sizeof(NevaFileIoV1);
        if (is_write) {
            if (private_tmp_write_bytes(temporary, (uint32_t)io->offset,
                                        inline_buf, io->data_length) < 0) {
                return NEVA_STATUS_NO_MEMORY;
            }
            temporary->mtime_sec = vfsd_now_sec();
            temporary->change_generation++;
            if (temporary->change_generation == 0U) {
                temporary->change_generation = 1U;
            }
        } else {
            private_tmp_read_bytes(temporary, (uint32_t)io->offset,
                                   inline_buf, io->data_length);
        }
        return NEVA_STATUS_OK;
    }
    if (!call->handle || call->payload_length != sizeof(NevaFileIoV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (io->flags != 0U || io->data_offset > VFSD_TMP_IO_MAX
        || io->data_length > VFSD_TMP_IO_MAX - io->data_offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus shm_status = vfsd_shm_validate(
        call->handle, io->data_offset, io->data_length, !is_write);
    if (shm_status != NEVA_STATUS_OK) return shm_status;
    if (io->data_length == 0U) {
        if (is_write) {
            if ((uint32_t)io->offset > temporary->data_length) {
                temporary->data_length = (uint32_t)io->offset;
            }
            temporary->mtime_sec = vfsd_now_sec();
            temporary->change_generation++;
            if (temporary->change_generation == 0U) {
                temporary->change_generation = 1U;
            }
        }
        return NEVA_STATUS_OK;
    }
    uint8_t* mapping = (uint8_t*)sys_shm_map(call->handle);
    if (!mapping || mapping == (void*)-1) return NEVA_STATUS_BAD_HANDLE;
    NevaStatus io_status = NEVA_STATUS_OK;
    if (is_write) {
        if (private_tmp_write_bytes(temporary, (uint32_t)io->offset,
                                    mapping + io->data_offset,
                                    io->data_length) < 0) {
            io_status = NEVA_STATUS_NO_MEMORY;
        } else {
            temporary->mtime_sec = vfsd_now_sec();
            temporary->change_generation++;
            if (temporary->change_generation == 0U) {
                temporary->change_generation = 1U;
            }
        }
    } else {
        private_tmp_read_bytes(temporary, (uint32_t)io->offset,
                               mapping + io->data_offset, io->data_length);
    }
    if (sys_shm_unmap(call->handle) < 0) return NEVA_STATUS_BAD_STATE;
    return io_status;
}
