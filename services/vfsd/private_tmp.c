#include "vfsd_internal.h"

#define VFSD_TMP_CHUNK_PAGES 16U
#define VFSD_TMP_CHUNK_BYTES (VFSD_TMP_CHUNK_PAGES * VFSD_TMP_PAGE_SIZE)
#define VFSD_TMP_MAX_CHUNKS 64U
#define VFSD_TMP_POOL_PAGES_MAX (VFSD_TMP_MAX_CHUNKS * VFSD_TMP_CHUNK_PAGES)
#define VFSD_TMP_BITMAP_WORDS (VFSD_TMP_POOL_PAGES_MAX / 64U)

#define VFSD_TMP_LOCK_MAX 64U
#define VFSD_TMP_LOCK_REAP_INTERVAL_MS 20ULL
#define VFSD_TMP_REAP_PROC_BYTES (32U * 1024U)
#define VFSD_TMP_REAP_PROC_CAP \
    (VFSD_TMP_REAP_PROC_BYTES / (uint32_t)sizeof(NevaProcInfoExV1))

typedef struct {
    uint32_t data_length;
    uint32_t generation;
    uint32_t change_generation;
    uint32_t name_hash;
    uint64_t mtime_sec;
    uint16_t mode;
    uint16_t lock_count;
    uint16_t page_count;
    uint8_t present;
    uint8_t name_length;
    char name[NEVA_FS_COMPONENT_MAX];
    uint16_t pages[VFSD_TMP_FILE_MAX_PAGES];
} VfsTmpFile;

typedef struct {
    uint32_t dir_gen;
    uint16_t active_count;
    uint16_t high_water;
    VfsTmpFile files[VFSD_TMP_SLOTS];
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

static VfsTmpLock g_tmp_locks[VFSD_TMP_LOCK_MAX];
static uint64_t g_tmp_lock_used_mask;
static uint32_t g_tmp_lock_active;
static NevaProcInfoExV1* g_tmp_reap_procs;
static uint64_t g_tmp_last_reap_ms;

static VfsTmpUnit* private_tmp_get_or_alloc_unit(uint16_t unit) {
    if (unit >= INITD_MAX_UNITS) return NULL;
    if (g_tmp_units[unit]) return g_tmp_units[unit];
    VfsTmpUnit* state = (VfsTmpUnit*)vfsd_mmap_anon(sizeof(VfsTmpUnit));
    if (!state) return NULL;
    state->dir_gen = 1U;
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

static uint16_t private_tmp_alloc_page(void) {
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

static void private_tmp_free_file_pages(VfsTmpFile* file) {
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

static int private_tmp_write_bytes(VfsTmpFile* file, uint32_t offset,
                                   const uint8_t* src, uint32_t length) {
    if (length == 0U) {
        if (offset > file->data_length) file->data_length = offset;
        return 0;
    }
    uint32_t first_page = offset / VFSD_TMP_PAGE_SIZE;
    uint32_t last_page = (offset + length - 1U) / VFSD_TMP_PAGE_SIZE;
    if (last_page >= VFSD_TMP_FILE_MAX_PAGES) return -1;

    uint16_t newly_alloc[VFSD_TMP_FILE_MAX_PAGES];
    uint32_t newly_count = 0U;
    for (uint32_t p = first_page; p <= last_page; p++) {
        if (file->pages[p] == 0U) {
            uint16_t pg = private_tmp_alloc_page();
            if (pg == 0U) {
                for (uint32_t k = 0; k < newly_count; k++) {
                    uint32_t rp = newly_alloc[k];
                    private_tmp_free_page(file->pages[rp], 0U);
                    file->pages[rp] = 0U;
                }
                return -1;
            }
            file->pages[p] = pg;
            newly_alloc[newly_count++] = (uint16_t)p;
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

static void private_tmp_read_bytes(const VfsTmpFile* file, uint32_t offset,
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
        if (u && u->files[l->slot].present
            && u->files[l->slot].generation == l->generation
            && u->files[l->slot].lock_count > 0U) {
            u->files[l->slot].lock_count--;
        }
    }
    l->active = 0U;
    g_tmp_lock_used_mask &= ~(1ULL << idx);
    if (g_tmp_lock_active > 0U) g_tmp_lock_active--;
}

static void private_tmp_clear_locks(VfsTmpFile* file, uint16_t unit,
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

static NevaStatus private_tmp_handle_lock(VfsTmpFile* file, uint16_t unit,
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
                || l->generation != gen || l->owner_pid != call->caller_pid) {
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
            .owner_pid = call->caller_pid,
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
        if (l->owner_pid == call->caller_pid) {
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
        .owner_pid = call->caller_pid,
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
    if ((rights & HANDLE_RIGHT_CREATE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_CREATE - 1U);
    }
    if ((rights & HANDLE_RIGHT_REMOVE) != 0) {
        methods |= 1U << (DIRECTORY_RPC_REMOVE - 1U);
    }
    return methods;
}

uint32_t vfsd_private_tmp_file_methods(uint32_t rights) {
    uint32_t methods = 0;
    if ((rights & HANDLE_RIGHT_METADATA_READ) != 0) {
        methods |= 1U << (REMOTE_FILE_RPC_QUERY - 1U);
    }
    if ((rights & HANDLE_RIGHT_READ_DATA) != 0) {
        methods |= (1U << (REMOTE_FILE_RPC_READ_AT - 1U))
            | (1U << (VFSD_FILE_RPC_LOCK - 1U));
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

static int private_tmp_unit(uint64_t object_id, uint64_t base) {
    return object_id > base && object_id <= base + INITD_MAX_UNITS
        ? (int)(object_id - base - 1U) : -1;
}

uint64_t vfsd_private_tmp_file_object_id(uint16_t unit, uint32_t slot,
                                         uint32_t generation) {
    return VFSD_TMP_FILE_TAG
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
    if (slot_out) *slot_out = (int)(index % VFSD_TMP_SLOTS);
    if (gen_out) *gen_out = gen;
    return (int)(index / VFSD_TMP_SLOTS);
}

static int private_tmp_find_slot(const VfsTmpUnit* unit_state,
                                 const uint8_t* name, uint16_t name_length,
                                 uint32_t name_hash) {
    if (!unit_state || unit_state->active_count == 0U) return -1;
    uint32_t limit = unit_state->high_water;
    if (limit > VFSD_TMP_SLOTS) limit = VFSD_TMP_SLOTS;
    for (uint32_t slot = 0; slot < limit; slot++) {
        const VfsTmpFile* f = &unit_state->files[slot];
        if (!f->present || f->name_length != name_length
            || f->name_hash != name_hash
            || !bytes_equal(name, f->name, name_length)) {
            continue;
        }
        return (int)slot;
    }
    return -1;
}

NevaStatus vfsd_private_tmp_resolve_file(uint16_t unit,
                                         const uint8_t* name,
                                         uint16_t name_length,
                                         uint32_t requested_rights,
                                         uint32_t* reply_handle) {
    if (unit >= INITD_MAX_UNITS || !g_tmp_units[unit]) {
        return NEVA_STATUS_NOT_FOUND;
    }
    uint32_t hash = vfsd_fnv1a_32(name, name_length);
    int slot = private_tmp_find_slot(g_tmp_units[unit], name, name_length, hash);
    if (slot < 0) return NEVA_STATUS_NOT_FOUND;
    uint32_t methods = vfsd_private_tmp_file_methods(requested_rights);
    if (!methods) return NEVA_STATUS_ACCESS_DENIED;
    *reply_handle = vfsd_mint_object(
        NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
        vfsd_private_tmp_file_object_id(
            unit, (uint32_t)slot, g_tmp_units[unit]->files[slot].generation),
        methods);
    return *reply_handle ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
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
    for (uint16_t index = 0; index < (*request)->name_length; index++) {
        if ((*name)[index] < 0x20U || (*name)[index] > 0x7EU
            || (*name)[index] == '/' || (*name)[index] == '\\') return 0;
    }
    if (((*request)->name_length == 1U && (*name)[0] == '.')
        || ((*request)->name_length == 2U && (*name)[0] == '.'
            && (*name)[1] == '.')) {
        return 0;
    }
    return 1;
}

NevaStatus vfsd_serve_private_tmp_directory(
        const NevaServiceInvocation* call, uint32_t* reply_handle) {
    int unit = private_tmp_unit(call->object_id, VFSD_TMP_DIRECTORY_BASE);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == DIRECTORY_RPC_QUERY
        && call->payload_length == sizeof(NevaDirectoryInfoV1)) {
        VfsTmpUnit* unit_state = g_tmp_units[unit];
        uint32_t dir_gen = unit_state ? unit_state->dir_gen : 1U;
        NevaDirectoryInfoV1* info =
            (NevaDirectoryInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaDirectoryInfoV1){
            .magic = NEVA_DIRECTORY_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + (uint64_t)unit + 1U,
            .object_id = call->object_id,
            .object_generation = 1,
            .directory_generation = dir_gen,
            .rights = VFSD_WRITABLE_RIGHTS,
        };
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
        return vfsd_private_tmp_resolve_file(
            (uint16_t)unit, (uint8_t*)request + request->path_offset,
            request->path_length, request->requested_rights, reply_handle);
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
        if (request->kind != NEVA_FS_KIND_FILE) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if ((request->requested_rights
             & ~(VFSD_WRITABLE_RIGHTS | VFSD_REQUEST_META_RIGHTS)) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        uint32_t methods = vfsd_private_tmp_file_methods(
            request->requested_rights);
        if (!methods) return NEVA_STATUS_ACCESS_DENIED;
        VfsTmpUnit* unit_state = private_tmp_get_or_alloc_unit((uint16_t)unit);
        if (!unit_state) return NEVA_STATUS_NO_MEMORY;
        int free_slot = -1;
        uint32_t limit = unit_state->high_water;
        if (limit > VFSD_TMP_SLOTS) limit = VFSD_TMP_SLOTS;
        for (uint32_t slot = 0; slot < limit; slot++) {
            VfsTmpFile* candidate = &unit_state->files[slot];
            if (candidate->present) {
                if (request->name_length == candidate->name_length
                    && name_hash == candidate->name_hash
                    && bytes_equal(name, candidate->name, request->name_length)) {
                    return NEVA_STATUS_ALREADY_EXISTS;
                }
            } else if (free_slot < 0) {
                free_slot = (int)slot;
            }
        }
        if (free_slot < 0) {
            if (limit >= VFSD_TMP_SLOTS) return NEVA_STATUS_LIMIT_REACHED;
            free_slot = (int)limit;
        }
        VfsTmpFile* temporary = &unit_state->files[free_slot];
        uint32_t next_gen = temporary->generation + 1U;
        if (next_gen == 0U) next_gen = 1U;
        *reply_handle = vfsd_mint_object(
            NEVA_OBJECT_TYPE_REMOTE_FILE, NEVA_FILE_INTERFACE_ID,
            vfsd_private_tmp_file_object_id(
                (uint16_t)unit, (uint32_t)free_slot, next_gen),
            methods);
        if (!*reply_handle) {
            return NEVA_STATUS_NO_MEMORY;
        }
        temporary->generation = next_gen;
        temporary->present = 1U;
        temporary->name_length = (uint8_t)request->name_length;
        temporary->name_hash = name_hash;
        temporary->data_length = 0U;
        temporary->page_count = 0U;
        temporary->lock_count = 0U;
        temporary->change_generation = 1U;
        temporary->mtime_sec = vfsd_now_sec();
        temporary->mode = 0600U;
        memcpy(temporary->name, name, request->name_length);
        unit_state->active_count++;
        if ((uint32_t)free_slot + 1U > unit_state->high_water) {
            unit_state->high_water = (uint16_t)(free_slot + 1U);
        }
        unit_state->dir_gen++;
        if (unit_state->dir_gen == 0U) unit_state->dir_gen = 1U;
        return NEVA_STATUS_OK;
    }
    VfsTmpUnit* unit_state = g_tmp_units[unit];
    int slot = private_tmp_find_slot(unit_state, name, request->name_length,
                                     name_hash);
    if (slot < 0) return NEVA_STATUS_NOT_FOUND;
    VfsTmpFile* temporary = &unit_state->files[slot];
    private_tmp_clear_locks(temporary, (uint16_t)unit, (uint32_t)slot,
                            temporary->generation);
    private_tmp_free_file_pages(temporary);
    uint32_t next_gen = temporary->generation + 1U;
    if (next_gen == 0U) next_gen = 1U;
    temporary->present = 0U;
    temporary->name_length = 0U;
    temporary->name_hash = 0U;
    temporary->data_length = 0U;
    temporary->mode = 0U;
    temporary->lock_count = 0U;
    temporary->change_generation = 0U;
    temporary->mtime_sec = 0ULL;
    temporary->generation = next_gen;
    if (unit_state->active_count > 0U) unit_state->active_count--;
    while (unit_state->high_water > 0U
           && !unit_state->files[unit_state->high_water - 1U].present) {
        unit_state->high_water--;
    }
    unit_state->dir_gen++;
    if (unit_state->dir_gen == 0U) unit_state->dir_gen = 1U;
    return NEVA_STATUS_OK;
}

NevaStatus vfsd_serve_private_tmp_file(const NevaServiceInvocation* call) {
    int slot = 0;
    uint32_t gen = 0;
    int unit = vfsd_private_tmp_file_slot(call->object_id, &slot, &gen);
    if (unit < 0 || unit >= g_manifest.unit_count
        || !g_manifest.units[unit].private_tmp
        || !g_tmp_units[unit]) {
        return NEVA_STATUS_STALE;
    }
    VfsTmpFile* temporary = &g_tmp_units[unit]->files[slot];
    if (!temporary->present || temporary->generation != gen) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == REMOTE_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaRemoteFileInfoV1)) {
        NevaRemoteFileInfoV1* info =
            (NevaRemoteFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaRemoteFileInfoV1){
            .magic = NEVA_FILE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = VFSD_TMP_DIRECTORY_BASE + (uint64_t)unit + 1U,
            .object_id = call->object_id,
            .object_generation = temporary->generation,
            .rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
                | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
            .byte_size = temporary->data_length,
            .change_generation = temporary->change_generation,
            .mode = temporary->mode ? temporary->mode : 0600U,
            .mtime_sec = (uint32_t)temporary->mtime_sec,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == REMOTE_FILE_RPC_SET_METADATA
        && call->payload_length == sizeof(NevaFileMetadataV1)) {
        NevaFileMetadataV1* meta =
            (NevaFileMetadataV1*)(uintptr_t)call->arg0;
        if (meta->magic != NEVA_FILE_METADATA_MAGIC
            || meta->version != NEVA_FILESYSTEM_ABI_VERSION
            || meta->size != sizeof(*meta)
            || meta->fields == 0
            || (meta->fields & ~NEVA_METADATA_FIELDS_MASK) != 0
            || ((meta->fields & NEVA_METADATA_FIELD_MTIME) == 0 && meta->mtime_sec != 0)
            || ((meta->fields & NEVA_METADATA_FIELD_UID) == 0 && meta->owner_uid != 0)
            || ((meta->fields & NEVA_METADATA_FIELD_GID) == 0 && meta->owner_gid != 0)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (meta->expected_change_generation != 0
            && meta->expected_change_generation != temporary->change_generation) {
            return NEVA_STATUS_STALE;
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MODE) != 0) {
            temporary->mode = (uint16_t)(meta->mode & 0777U);
        }
        if ((meta->fields & NEVA_METADATA_FIELD_MTIME) != 0) {
            temporary->mtime_sec = meta->mtime_sec;
        }
        temporary->change_generation++;
        if (temporary->change_generation == 0U) temporary->change_generation = 1U;
        return NEVA_STATUS_OK;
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
    if (call->method == REMOTE_FILE_RPC_SYNC && call->payload_length == 0) {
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
