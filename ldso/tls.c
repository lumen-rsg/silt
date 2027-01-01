#include "ldso_internal.h"

#ifdef LDSO_HOST_TEST
#include <stdlib.h>
#else
#include "libneva.h"
#endif

#define LDSO_TLS_MAX_ALIGN (LDSO_PAGE_SIZE * 64U)
#define LDSO_DTV_INITIAL_THREADS 64U
#define LDSO_DTV_INITIAL_SLOTS 64U

static int tls_validate_object(const LdsoObject* obj) {
    if (!obj || !obj->has_tls) return 0;
    if (obj->tls_filesz > obj->tls_memsz) return -1;
    if (obj->tls_align != 0U
        && ((obj->tls_align & (obj->tls_align - 1U)) != 0U
            || obj->tls_align > LDSO_TLS_MAX_ALIGN)) {
        return -1;
    }
    return 0;
}

static int tls_align_up_checked(size_t value, size_t align, size_t* out) {
    if (align <= 1U) {
        *out = value;
        return 0;
    }
    if ((align & (align - 1U)) != 0U) return -1;
    size_t mask = align - 1U;
    size_t sum = 0;
    if (__builtin_add_overflow(value, mask, &sum)) return -1;
    *out = sum & ~mask;
    return 0;
}

static int tls_page_up_checked(size_t value, size_t* out) {
    size_t sum = 0;
    if (__builtin_add_overflow(value, (size_t)(LDSO_PAGE_SIZE - 1U), &sum)) {
        return -1;
    }
    *out = sum & ~(size_t)(LDSO_PAGE_SIZE - 1U);
    return 0;
}

static void* tls_alloc_pages(size_t size, size_t* map_size_out) {
    size_t req = size ? size : LDSO_PAGE_SIZE;
    size_t map_size = 0;
    if (tls_page_up_checked(req, &map_size) < 0 || map_size == 0U) {
        return NULL;
    }
#ifdef LDSO_HOST_TEST
    void* mem = calloc(1U, map_size);
    if (!mem) return NULL;
    if (map_size_out) *map_size_out = map_size;
    return mem;
#else
    int64_t mapped = sys_mmap_raw(
        NULL, map_size, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        NEVA_INVALID_HANDLE, 0);
    if (mapped < (int64_t)USER_MMAP_BASE) return NULL;
    if (map_size_out) *map_size_out = map_size;
    return (void*)(uintptr_t)mapped;
#endif
}

static void tls_free_pages(void* base, size_t map_size) {
    if (!base || map_size == 0U) return;
#ifdef LDSO_HOST_TEST
    (void)map_size;
    free(base);
#else
    (void)sys_munmap(base, map_size);
#endif
}

static void* tls_alloc_aligned_block(size_t memsz, size_t align,
                                     void** map_base_out,
                                     size_t* map_size_out) {
    size_t eff_align = align < 16U ? 16U : align;
    if ((eff_align & (eff_align - 1U)) != 0U || eff_align > LDSO_TLS_MAX_ALIGN) {
        return NULL;
    }
    size_t alloc_sz = memsz ? memsz : 1U;
    size_t raw_need = alloc_sz;
#ifdef LDSO_HOST_TEST
    int need_pad = (eff_align > 16U);
#else
    int need_pad = (eff_align > LDSO_PAGE_SIZE);
#endif
    if (need_pad) {
        if (__builtin_add_overflow(raw_need, eff_align, &raw_need)) {
            return NULL;
        }
    }
    size_t map_size = 0;
    void* base = tls_alloc_pages(raw_need, &map_size);
    if (!base) return NULL;

    uintptr_t aligned = (uintptr_t)base;
    if (need_pad) {
        uintptr_t mask = (uintptr_t)eff_align - 1U;
        uintptr_t sum = 0;
        if (__builtin_add_overflow(aligned, mask, &sum)) {
            tls_free_pages(base, map_size);
            return NULL;
        }
        aligned = sum & ~mask;
    }
    *map_base_out = base;
    *map_size_out = map_size;
    return (void*)aligned;
}

static void copy_tls_image_to(void* dst_ptr, const LdsoObject* obj) {
    if (!dst_ptr || !obj || !obj->has_tls) return;
    uint8_t* dst = (uint8_t*)dst_ptr;
    if (obj->tls_filesz > 0U && obj->tls_init_image) {
        ld_memcpy(dst, (const void*)obj->tls_init_image, obj->tls_filesz);
    }
    if (obj->tls_memsz > obj->tls_filesz) {
        ld_memset(dst + obj->tls_filesz, 0, obj->tls_memsz - obj->tls_filesz);
    }
}

static void copy_tls_image(uintptr_t tp, const LdsoObject* obj) {
    if (!tp || !obj || !obj->has_tls) return;
    copy_tls_image_to((void*)(tp + obj->tls_offset), obj);
}

static int modid_in_use(const LdsoState* state, uint64_t modid) {
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* o = &state->objects[i];
        if (o->used && o->has_tls && o->tls_modid == modid) {
            return 1;
        }
    }
    return 0;
}

static LdsoThreadDtv* find_or_create_thread_dtv(LdsoState* state, uintptr_t tp) {
    for (size_t i = 0; i < state->tls_dtv_count; i++) {
        if (state->tls_dtvs[i].tp == tp) {
            return &state->tls_dtvs[i];
        }
    }
    if (state->tls_dtv_count >= state->tls_dtv_cap) {
        size_t new_cap = state->tls_dtv_cap
            ? state->tls_dtv_cap * 2U : LDSO_DTV_INITIAL_THREADS;
        size_t need_bytes = 0;
        if (new_cap < state->tls_dtv_cap
            || __builtin_mul_overflow(new_cap, sizeof(LdsoThreadDtv),
                                      &need_bytes)) {
            return NULL;
        }
        size_t new_map_size = 0;
        LdsoThreadDtv* new_arr =
            (LdsoThreadDtv*)tls_alloc_pages(need_bytes, &new_map_size);
        if (!new_arr) return NULL;
        if (state->tls_dtvs && state->tls_dtv_count > 0U) {
            ld_memcpy(new_arr, state->tls_dtvs,
                      state->tls_dtv_count * sizeof(LdsoThreadDtv));
        }
        if (state->tls_dtvs) {
            tls_free_pages(state->tls_dtvs, state->tls_dtv_map_size);
        }
        state->tls_dtvs = new_arr;
        state->tls_dtv_cap = new_map_size / sizeof(LdsoThreadDtv);
        state->tls_dtv_map_size = new_map_size;
    }
    LdsoThreadDtv* dtv = &state->tls_dtvs[state->tls_dtv_count++];
    ld_memset(dtv, 0, sizeof(*dtv));
    dtv->tp = tp;
    return dtv;
}

static int ensure_fast_dtv(LdsoThreadDtv* dtv, uint64_t modid) {
    LdsoFastDtv* cur = dtv->fast;
    if (cur && (size_t)modid < cur->cap) return 0;
    size_t new_cap = cur ? cur->cap : LDSO_DTV_INITIAL_SLOTS;
    while (new_cap <= (size_t)modid) {
        if (__builtin_mul_overflow(new_cap, 2U, &new_cap)) return -1;
    }
    size_t entries_bytes = 0;
    size_t need_bytes = 0;
    if (__builtin_mul_overflow(new_cap, sizeof(LdsoDtvEntry), &entries_bytes)
        || __builtin_add_overflow(sizeof(LdsoFastDtv), entries_bytes, &need_bytes)) {
        return -1;
    }
    size_t new_map_size = 0;
    LdsoFastDtv* nf = (LdsoFastDtv*)tls_alloc_pages(need_bytes, &new_map_size);
    if (!nf) return -1;
    nf->magic = LDSO_FAST_DTV_MAGIC;
    nf->state_gen = 0U;
    nf->tp = dtv->tp;
    nf->cap = (new_map_size - sizeof(LdsoFastDtv)) / sizeof(LdsoDtvEntry);
    nf->map_size = new_map_size;
    if (cur && cur->cap > 0U) {
        ld_memcpy(nf->entries, cur->entries, cur->cap * sizeof(LdsoDtvEntry));
    }
    dtv->fast = nf;
    if (dtv->tp && (dtv->tp & (sizeof(uintptr_t) - 1U)) == 0U) {
        __atomic_store_n((LdsoFastDtv**)dtv->tp, nf, __ATOMIC_RELEASE);
    }
    if (cur) {
        tls_free_pages(cur, cur->map_size);
    }
    return 0;
}

int ldso_tls_init(LdsoState* state) {
    if (!state) return -1;
    size_t cursor = LDSO_TLS_GAP_ABOVE_TP;
    state->tls_next_modid = 0;
    state->tls_static_modid_max = 0;
    if (state->tls_generation == 0U) state->tls_generation = 1U;

    for (size_t i = 0; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->has_tls) continue;
        if (tls_validate_object(obj) < 0) {
            ld_set_error(state, "invalid TLS metadata in ", obj->soname);
            return -1;
        }
        size_t align = obj->tls_align < 16U ? 16U : obj->tls_align;
        size_t aligned = 0;
        size_t next_cursor = 0;
        if (tls_align_up_checked(cursor, align, &aligned) < 0
            || __builtin_add_overflow(aligned, obj->tls_memsz, &next_cursor)) {
            ld_set_error(state, "TLS layout overflow in ", obj->soname);
            return -1;
        }
        obj->tls_offset = aligned;
        obj->tls_is_dynamic = 0;
        obj->tls_no_static_offset = 0;
        obj->tls_modid = ++state->tls_next_modid;
        obj->tls_generation = ++state->tls_generation;
        if (obj->tls_modid <= LDSO_MAX_OBJECTS) {
            state->tls_static_offsets[obj->tls_modid] = aligned;
            state->tls_modid_to_obj[obj->tls_modid] = obj;
        }
        cursor = next_cursor;
    }

    size_t total_need = 0;
    size_t block_size = 0;
    if (__builtin_add_overflow((size_t)LDSO_TLS_HEADROOM, cursor, &total_need)
        || __builtin_add_overflow(total_need, (size_t)LDSO_TLS_SURPLUS,
                                  &total_need)
        || tls_page_up_checked(total_need, &block_size) < 0
        || block_size < LDSO_TLS_HEADROOM) {
        ld_set_error(state, "TLS block size overflow", "");
        return -1;
    }

    size_t mapped_size = 0;
    void* mapped = tls_alloc_pages(block_size, &mapped_size);
    if (!mapped) {
        ld_set_error(state, "failed to allocate TLS block", "");
        return -1;
    }

    state->tls_block_base = (uintptr_t)mapped;
    state->tls_block_size = mapped_size;
    state->tls_tp = state->tls_block_base + LDSO_TLS_HEADROOM;
    state->tls_bootstrap_used_above_tp = cursor;
    state->tls_used_above_tp = cursor;
    state->tls_cap_above_tp = mapped_size - LDSO_TLS_HEADROOM;
    __atomic_store_n(&state->tls_static_modid_max, state->tls_next_modid,
                     __ATOMIC_RELEASE);

    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (obj->used && obj->has_tls) {
            copy_tls_image(state->tls_tp, obj);
        }
    }

#ifndef LDSO_HOST_TEST
    ldso_arch_set_tp(state->tls_tp);
#endif
    return 0;
}

int ldso_tls_assign_object(LdsoState* state, LdsoObject* obj) {
    if (!state) return -1;
    if (!obj || !obj->has_tls || obj->tls_modid != 0U) return 0;
    if (tls_validate_object(obj) < 0) {
        ld_set_error(state, "invalid TLS metadata in ", obj->soname);
        return -1;
    }
    if (!state->tls_tp) {
        ld_set_error(state, "TLS not initialized for ", obj->soname);
        return -1;
    }

    // Recycle a freed dynamic modid if available; otherwise allocate a fresh one.
    uint64_t modid = 0;
    for (uint64_t cand = state->tls_static_modid_max + 1U;
         cand <= state->tls_next_modid; cand++) {
        if (!modid_in_use(state, cand)) {
            modid = cand;
            break;
        }
    }
    if (modid == 0U) {
        modid = ++state->tls_next_modid;
    }

    obj->tls_is_dynamic = 1;
    obj->tls_modid = modid;
    uint64_t next_gen = state->tls_generation + 1U;
    obj->tls_generation = next_gen;
    if (modid <= LDSO_MAX_OBJECTS) {
        state->tls_modid_to_obj[modid] = obj;
    }
    __atomic_store_n(&state->tls_generation, next_gen, __ATOMIC_RELEASE);

    // Always place dlopen() TLS objects in per-thread dynamic DTV storage.
    // Static offsets into main's LDSO_TLS_SURPLUS are unsafe for pre-existing
    // worker threads whose TLS blocks omit dlopen() modules, and break >16 KiB
    // modules under default AArch64 R_AARCH64_TLSDESC codegen.
    obj->tls_offset = 0;
    obj->tls_no_static_offset = 1;
    return 0;
}

LdsoTlsDescArg* ldso_tls_alloc_desc(LdsoObject* obj, uint64_t modid,
                                    size_t offset) {
    if (!obj || modid == 0U) return NULL;
    LdsoTlsDescChunk* chunk = obj->tlsdesc_chunks;
    if (!chunk || chunk->used >= LDSO_TLSDESC_CHUNK_CAP) {
        size_t map_size = 0;
        chunk = (LdsoTlsDescChunk*)tls_alloc_pages(
            sizeof(LdsoTlsDescChunk), &map_size);
        if (!chunk) return NULL;
        chunk->next = obj->tlsdesc_chunks;
        chunk->used = 0U;
        obj->tlsdesc_chunks = chunk;
    }
    LdsoTlsDescArg* arg = &chunk->items[chunk->used++];
    arg->modid = (size_t)modid;
    arg->offset = offset;
    return arg;
}

void ldso_tls_free_object_descs(LdsoObject* obj) {
    if (!obj) return;
    LdsoTlsDescChunk* chunk = obj->tlsdesc_chunks;
    obj->tlsdesc_chunks = NULL;
    while (chunk) {
        LdsoTlsDescChunk* next = chunk->next;
        tls_free_pages(chunk, LDSO_PAGE_SIZE);
        chunk = next;
    }
}

void ldso_tls_invalidate_object(LdsoState* state, LdsoObject* obj) {
    if (!state || !obj || !obj->has_tls || obj->tls_modid == 0U) return;

    ldso_lock_acquire(&state->lock);
    uint64_t modid = obj->tls_modid;
    uint64_t gen = obj->tls_generation;
    if (modid <= LDSO_MAX_OBJECTS && state->tls_modid_to_obj[modid] == obj) {
        state->tls_modid_to_obj[modid] = NULL;
    }
    __atomic_store_n(&state->tls_generation, state->tls_generation + 1U,
                     __ATOMIC_RELEASE);

    if (obj->tls_is_dynamic && state->tls_dtvs) {
        for (size_t i = 0; i < state->tls_dtv_count; i++) {
            LdsoFastDtv* fast = state->tls_dtvs[i].fast;
            if (!fast) continue;
            __atomic_store_n(&fast->state_gen, 0U, __ATOMIC_RELEASE);
            if ((size_t)modid < fast->cap) {
                LdsoDtvEntry* e = &fast->entries[modid];
                if (e->map_base != NULL
                    && (e->generation == gen || gen == 0U)) {
                    __atomic_store_n(&e->ptr, NULL, __ATOMIC_RELEASE);
                    tls_free_pages(e->map_base, e->map_size);
                    ld_memset(e, 0, sizeof(*e));
                }
            }
        }
    }

    int had_static = (obj->tls_is_dynamic && !obj->tls_no_static_offset);
    obj->tls_modid = 0;
    obj->tls_generation = 0;
    obj->tls_offset = 0;
    obj->tls_no_static_offset = 0;

    if (had_static) {
        size_t max_end = state->tls_bootstrap_used_above_tp;
        for (size_t i = 0; i < state->object_count; i++) {
            const LdsoObject* cur = &state->objects[i];
            if (cur == obj || !cur->used || !cur->has_tls
                || cur->tls_no_static_offset) {
                continue;
            }
            size_t end = 0;
            if (!__builtin_add_overflow(cur->tls_offset, cur->tls_memsz, &end)
                && end > max_end) {
                max_end = end;
            }
        }
        if (max_end < state->tls_used_above_tp
            && state->tls_used_above_tp <= state->tls_cap_above_tp
            && state->tls_tp) {
            ld_memset((void*)(state->tls_tp + max_end), 0,
                      state->tls_used_above_tp - max_end);
        }
        state->tls_used_above_tp = max_end;
    }

    ldso_tls_free_object_descs(obj);
    ldso_lock_release(&state->lock);
}

void* ldso_tls_get_addr_for_tp(LdsoState* state, uintptr_t tp,
                               const size_t* v) {
    if (!state || !v || !state->tls_tp) return NULL;
    if (!tp) tp = state->tls_tp;

    uint64_t modid = (uint64_t)v[0];
    size_t offset = v[1];
    if (modid == 0U) return NULL;

    // Lock-free fast path #1: bootstrap static TLS module.
    uint64_t static_max =
        __atomic_load_n(&state->tls_static_modid_max, __ATOMIC_ACQUIRE);
    if (__builtin_expect(modid <= static_max && modid <= LDSO_MAX_OBJECTS, 1)) {
        size_t static_off = state->tls_static_offsets[modid];
        if (__builtin_expect(static_off != 0U, 1)) {
            return (void*)(tp + static_off + offset);
        }
    }

    // Lock-free fast path #2: thread-local DTV stored in Variant-I TCB slot [tp].
    if (__builtin_expect((tp & (sizeof(uintptr_t) - 1U)) == 0U, 1)) {
        LdsoFastDtv* fast =
            __atomic_load_n((LdsoFastDtv* const*)tp, __ATOMIC_ACQUIRE);
        uint64_t cur_gen =
            __atomic_load_n(&state->tls_generation, __ATOMIC_ACQUIRE);
        if (__builtin_expect(
                fast != NULL && fast->magic == LDSO_FAST_DTV_MAGIC
                && fast->tp == tp
                && __atomic_load_n(&fast->state_gen, __ATOMIC_ACQUIRE) == cur_gen
                && (size_t)modid < fast->cap, 1)) {
            void* ptr =
                __atomic_load_n(&fast->entries[modid].ptr, __ATOMIC_ACQUIRE);
            if (__builtin_expect(ptr != NULL, 1)) {
                return (void*)((uintptr_t)ptr + offset);
            }
        }
    }

    void* result = NULL;
    ldso_lock_acquire(&state->lock);

    const LdsoObject* target = NULL;
    if (modid <= LDSO_MAX_OBJECTS) {
        const LdsoObject* cand = state->tls_modid_to_obj[modid];
        if (cand && cand->used && cand->has_tls && cand->tls_modid == modid) {
            target = cand;
        }
    }
    if (!target) {
        for (size_t i = 0; i < state->object_count; i++) {
            const LdsoObject* obj = &state->objects[i];
            if (obj->used && obj->has_tls && obj->tls_modid == modid) {
                target = obj;
                break;
            }
        }
    }

    if (target) {
        if (!target->tls_is_dynamic) {
            result = (void*)(tp + target->tls_offset + offset);
        } else {
            LdsoThreadDtv* dtv = find_or_create_thread_dtv(state, tp);
            if (dtv && ensure_fast_dtv(dtv, modid) == 0) {
                LdsoFastDtv* fast = dtv->fast;
                LdsoDtvEntry* e = &fast->entries[modid];
                if (e->ptr != NULL && e->generation == target->tls_generation) {
                    __atomic_store_n(&fast->state_gen, state->tls_generation,
                                     __ATOMIC_RELEASE);
                    result = (void*)((uintptr_t)e->ptr + offset);
                } else {
                    if (e->map_base != NULL) {
                        __atomic_store_n(&e->ptr, NULL, __ATOMIC_RELEASE);
                        tls_free_pages(e->map_base, e->map_size);
                        ld_memset(e, 0, sizeof(*e));
                    }
                    void* map_base = NULL;
                    size_t map_size = 0;
                    void* block = tls_alloc_aligned_block(
                        target->tls_memsz, target->tls_align,
                        &map_base, &map_size);
                    if (block) {
                        copy_tls_image_to(block, target);
                        e->map_base = map_base;
                        e->map_size = map_size;
                        e->generation = target->tls_generation;
                        __atomic_store_n(&e->ptr, block, __ATOMIC_RELEASE);
                        __atomic_store_n(&fast->state_gen, state->tls_generation,
                                         __ATOMIC_RELEASE);
                        result = (void*)((uintptr_t)block + offset);
                    }
                }
            }
        }
    }

    ldso_lock_release(&state->lock);
    return result;
}

void* ldso_tls_peek_addr_locked(LdsoState* state, uintptr_t tp,
                                const LdsoObject* obj) {
    if (!state || !obj || !obj->used || !obj->has_tls || obj->tls_modid == 0U
        || !state->tls_tp) {
        return NULL;
    }
    if (!tp) tp = state->tls_tp;
    if (!obj->tls_is_dynamic && !obj->tls_no_static_offset) {
        return (void*)(tp + obj->tls_offset);
    }
    if (!state->tls_dtvs) return NULL;
    uint64_t modid = obj->tls_modid;
    for (size_t i = 0; i < state->tls_dtv_count; i++) {
        if (state->tls_dtvs[i].tp != tp) continue;
        const LdsoFastDtv* fast = state->tls_dtvs[i].fast;
        if (fast && (size_t)modid < fast->cap
            && fast->entries[modid].generation == obj->tls_generation) {
            return fast->entries[modid].ptr;
        }
        break;
    }
    return NULL;
}

void ldso_tls_destroy_thread(LdsoState* state, uintptr_t tp) {
    if (!state || !tp) return;
    ldso_lock_acquire(&state->lock);
    if (state->tls_dtvs) {
        for (size_t i = 0; i < state->tls_dtv_count; i++) {
            if (state->tls_dtvs[i].tp != tp) continue;
            LdsoFastDtv* fast = state->tls_dtvs[i].fast;
            if ((tp & (sizeof(uintptr_t) - 1U)) == 0U) {
                __atomic_store_n((LdsoFastDtv**)tp, NULL, __ATOMIC_RELEASE);
            }
            if (fast) {
                for (size_t m = 0; m < fast->cap; m++) {
                    if (fast->entries[m].map_base) {
                        tls_free_pages(fast->entries[m].map_base,
                                       fast->entries[m].map_size);
                    }
                }
                tls_free_pages(fast, fast->map_size);
            }
            state->tls_dtv_count--;
            if (i < state->tls_dtv_count) {
                state->tls_dtvs[i] = state->tls_dtvs[state->tls_dtv_count];
            }
            ld_memset(&state->tls_dtvs[state->tls_dtv_count], 0,
                      sizeof(LdsoThreadDtv));
            break;
        }
    }
    ldso_lock_release(&state->lock);
}

void ldso_tls_destroy_all(LdsoState* state) {
    if (!state) return;
    ldso_lock_acquire(&state->lock);
    if (state->tls_dtvs) {
        for (size_t i = 0; i < state->tls_dtv_count; i++) {
            LdsoThreadDtv* dtv = &state->tls_dtvs[i];
            if (dtv->tp && (dtv->tp & (sizeof(uintptr_t) - 1U)) == 0U) {
                __atomic_store_n((LdsoFastDtv**)dtv->tp, NULL, __ATOMIC_RELEASE);
            }
            if (dtv->fast) {
                for (size_t m = 0; m < dtv->fast->cap; m++) {
                    if (dtv->fast->entries[m].map_base) {
                        tls_free_pages(dtv->fast->entries[m].map_base,
                                       dtv->fast->entries[m].map_size);
                    }
                }
                tls_free_pages(dtv->fast, dtv->fast->map_size);
            }
        }
        tls_free_pages(state->tls_dtvs, state->tls_dtv_map_size);
        state->tls_dtvs = NULL;
        state->tls_dtv_count = 0;
        state->tls_dtv_cap = 0;
        state->tls_dtv_map_size = 0;
    }
    for (size_t i = 0; i < state->object_count; i++) {
        ldso_tls_free_object_descs(&state->objects[i]);
    }
    if (state->tls_block_base && state->tls_block_size > 0U) {
        tls_free_pages((void*)state->tls_block_base, state->tls_block_size);
        state->tls_block_base = 0;
        state->tls_block_size = 0;
        state->tls_tp = 0;
    }
    ldso_lock_release(&state->lock);
}

#ifndef LDSO_HOST_TEST
__attribute__((used, visibility("hidden")))
uintptr_t ldso_tlsdesc_dynamic_resolve(const LdsoTlsDescArg* desc) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !desc || !state->tls_tp) {
        ld_die(state && state->console ? state->console : 1U,
               "invalid dynamic TLSDESC state");
    }
    uintptr_t tp = ldso_arch_get_tp();
    if (!tp) tp = state->tls_tp;
    size_t pair[2] = { desc->modid, desc->offset };
    void* addr = ldso_tls_get_addr_for_tp(state, tp, pair);
    if (!addr) {
        ld_die(state->console ? state->console : 1U,
               "failed to allocate dynamic TLS block");
    }
    return (uintptr_t)addr - tp;
}

__attribute__((visibility("default")))
void* __tls_get_addr(const size_t* v) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !v || !state->tls_tp) return NULL;
    uintptr_t tp = ldso_arch_get_tp();
    if (!tp) tp = state->tls_tp;
    return ldso_tls_get_addr_for_tp(state, tp, v);
}

__attribute__((visibility("default")))
void _dl_tls_destroy_thread(uintptr_t tp) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state) return;
    if (!tp) tp = ldso_arch_get_tp();
    ldso_tls_destroy_thread(state, tp);
}

__attribute__((visibility("default")))
int _dl_tls_info(uintptr_t* tp_out, size_t* headroom_out) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !state->tls_tp) return -1;
    if (tp_out) *tp_out = state->tls_tp;
    if (headroom_out) *headroom_out = LDSO_TLS_HEADROOM;
    return 0;
}

__attribute__((visibility("default")))
int _dl_tls_layout(size_t* above_tp_out, size_t* align_out, size_t* count_out) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !state->tls_tp) return -1;
    ldso_lock_acquire(&state->lock);
    size_t max_align = 16U;
    size_t count = 0U;
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (obj->used && obj->has_tls && !obj->tls_is_dynamic
            && !obj->tls_no_static_offset) {
            if (obj->tls_align > max_align) max_align = obj->tls_align;
            count++;
        }
    }
    if (above_tp_out) *above_tp_out = state->tls_bootstrap_used_above_tp;
    if (align_out) *align_out = max_align;
    if (count_out) *count_out = count;
    ldso_lock_release(&state->lock);
    return 0;
}

__attribute__((visibility("default")))
int _dl_tls_get_module(size_t index, void** image_out, size_t* filesz_out,
                       size_t* memsz_out, size_t* align_out,
                       size_t* offset_out) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !state->tls_tp) return -1;
    int rc = -1;
    ldso_lock_acquire(&state->lock);
    size_t seen = 0U;
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->has_tls || obj->tls_is_dynamic
            || obj->tls_no_static_offset) {
            continue;
        }
        if (seen == index) {
            if (image_out) *image_out = (void*)(uintptr_t)obj->tls_init_image;
            if (filesz_out) *filesz_out = obj->tls_filesz;
            if (memsz_out) *memsz_out = obj->tls_memsz;
            if (align_out) *align_out = obj->tls_align < 16U ? 16U : obj->tls_align;
            if (offset_out) *offset_out = obj->tls_offset;
            rc = 0;
            break;
        }
        seen++;
    }
    ldso_lock_release(&state->lock);
    return rc;
}
#endif
