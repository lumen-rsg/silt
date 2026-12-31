#include "ldso_internal.h"

#ifndef LDSO_HOST_TEST
#include <dlfcn.h>
#endif

static LdsoState* g_dlfcn_state;

#ifndef LDSO_HOST_TEST
static int object_contains_addr(const LdsoObject* obj, uintptr_t target);
#endif

void ldso_register_dlfcn_state(LdsoState* state) {
    g_dlfcn_state = state;
}

LdsoState* ldso_get_dlfcn_state(void) {
    return g_dlfcn_state;
}

static LdsoObject* find_object_handle(LdsoState* state, const void* handle) {
    if (!state || !handle) return NULL;
    for (size_t i = 0; i < state->object_count; i++) {
        if (state->objects[i].used
            && (const void*)&state->objects[i] == handle) {
            return &state->objects[i];
        }
    }
    return NULL;
}

static void invoke_init_functions(uintptr_t init_fn,
                                  const uintptr_t* init_array,
                                  size_t init_arraysz) {
    typedef void (*InitFn)(void);
    if (init_fn != 0U && init_fn != (uintptr_t)-1) {
        ((InitFn)init_fn)();
    }
    if (init_array && init_arraysz > 0U) {
        size_t count = init_arraysz / sizeof(uintptr_t);
        for (size_t fn_idx = 0; fn_idx < count; fn_idx++) {
            InitFn fn = (InitFn)init_array[fn_idx];
            if (fn && (uintptr_t)fn != (uintptr_t)-1) fn();
        }
    }
}

static void invoke_fini_functions(const uintptr_t* fini_array,
                                  size_t fini_arraysz,
                                  uintptr_t fini_fn) {
    typedef void (*FiniFn)(void);
    if (fini_array && fini_arraysz > 0U) {
        size_t count = fini_arraysz / sizeof(uintptr_t);
        for (size_t idx = count; idx > 0; idx--) {
            FiniFn fn = (FiniFn)fini_array[idx - 1U];
            if (fn && (uintptr_t)fn != (uintptr_t)-1) fn();
        }
    }
    if (fini_fn != 0U && fini_fn != (uintptr_t)-1) {
        ((FiniFn)fini_fn)();
    }
}

static void collect_init_order(LdsoState* state, size_t idx,
                               uint8_t visiting[LDSO_MAX_OBJECTS],
                               uint8_t queued[LDSO_MAX_OBJECTS],
                               size_t order[LDSO_MAX_OBJECTS],
                               size_t* order_count) {
    if (idx >= state->object_count) return;
    LdsoObject* obj = &state->objects[idx];
    if (!obj->used || obj->initialized || obj->is_ldso
        || visiting[idx] || queued[idx]) {
        return;
    }
    visiting[idx] = 1;
    if (obj->dep_count > 0U) {
        for (size_t n = 0; n < obj->dep_count; n++) {
            collect_init_order(state, obj->dep_indices[n], visiting, queued,
                               order, order_count);
        }
    } else {
        for (size_t n = 0; n < obj->needed_count; n++) {
            LdsoObject* dep = ldso_find_loaded(state, obj->needed[n]);
            if (dep) {
                size_t dep_idx = (size_t)(dep - state->objects);
                collect_init_order(state, dep_idx, visiting, queued,
                                   order, order_count);
            }
        }
    }
    visiting[idx] = 0;
    queued[idx] = 1;
    if (*order_count < LDSO_MAX_OBJECTS) {
        order[(*order_count)++] = idx;
    }
}

void ldso_run_init_arrays(LdsoState* state, size_t first_index) {
    if (!state) return;
    size_t order[LDSO_MAX_OBJECTS];
    size_t order_count = 0;

    ldso_lock_acquire(&state->lock);
    uint8_t visiting[LDSO_MAX_OBJECTS];
    uint8_t queued[LDSO_MAX_OBJECTS];
    ld_memset(visiting, 0, sizeof(visiting));
    ld_memset(queued, 0, sizeof(queued));
    for (size_t i = state->object_count; i > first_index; i--) {
        collect_init_order(state, i - 1U, visiting, queued,
                           order, &order_count);
    }
    ldso_lock_release(&state->lock);

    for (size_t k = 0; k < order_count; k++) {
        uintptr_t init_fn = 0;
        const uintptr_t* init_array = NULL;
        size_t init_arraysz = 0;
        int should_run = 0;

        ldso_lock_acquire(&state->lock);
        size_t idx = order[k];
        if (idx < state->object_count) {
            LdsoObject* obj = &state->objects[idx];
            if (obj->used && !obj->initialized && !obj->is_ldso) {
                obj->initialized = 1;
                init_fn = obj->init_fn;
                init_array = obj->init_array;
                init_arraysz = obj->init_arraysz;
                should_run = 1;
            }
        }
        ldso_lock_release(&state->lock);

        if (should_run) {
            invoke_init_functions(init_fn, init_array, init_arraysz);
        }
    }
}

#ifndef LDSO_HOST_TEST
__attribute__((visibility("default")))
void _dl_run_init_arrays(void) {
    if (g_dlfcn_state) ldso_run_init_arrays(g_dlfcn_state, 0);
}
#endif

void ldso_run_fini_array(LdsoObject* obj) {
    if (!obj || !obj->used || !obj->initialized || obj->fini_run || obj->is_ldso) {
        return;
    }
    obj->fini_run = 1;
    invoke_fini_functions(obj->fini_array, obj->fini_arraysz, obj->fini_fn);
}

typedef struct {
    size_t idx;
    const uintptr_t* fini_array;
    size_t fini_arraysz;
    uintptr_t fini_fn;
    int run_fini;
} LdsoPendingUnload;

int ldso_dlclose_state(LdsoState* state, void* handle) {
    if (!state || !handle) return -1;

    LdsoPendingUnload pending[LDSO_MAX_OBJECTS];
    size_t pending_count = 0;

    ldso_lock_acquire(&state->lock);
    LdsoObject* root = find_object_handle(state, handle);
    if (!root) {
        ld_set_error(state, "invalid dlopen handle", "");
        ldso_lock_release(&state->lock);
        return -1;
    }

    if (root->ref_count > 0U) root->ref_count--;
    if (root->ref_count == 0U && !root->nodelete
        && !root->is_main && !root->is_ldso) {
        uint8_t unloading[LDSO_MAX_OBJECTS];
        size_t queue[LDSO_MAX_OBJECTS];
        ld_memset(unloading, 0, sizeof(unloading));
        size_t q_head = 0;
        size_t q_tail = 0;

        size_t root_idx = (size_t)(root - state->objects);
        unloading[root_idx] = 1U;
        queue[q_tail++] = root_idx;

        while (q_head < q_tail) {
            size_t cur_idx = queue[q_head++];
            LdsoObject* cur = &state->objects[cur_idx];
            if (pending_count < LDSO_MAX_OBJECTS) {
                int should_fini = (cur->initialized && !cur->fini_run
                                   && !cur->is_ldso);
                if (should_fini) cur->fini_run = 1;
                pending[pending_count++] = (LdsoPendingUnload){
                    .idx = cur_idx,
                    .fini_array = should_fini ? cur->fini_array : NULL,
                    .fini_arraysz = should_fini ? cur->fini_arraysz : 0U,
                    .fini_fn = should_fini ? cur->fini_fn : 0U,
                    .run_fini = should_fini,
                };
            }
            cur->global = 0;

            for (size_t d = 0; d < cur->dep_count; d++) {
                size_t dep_idx = cur->dep_indices[d];
                if (dep_idx >= state->object_count) continue;
                LdsoObject* dep = &state->objects[dep_idx];
                if (!dep->used) continue;
                if (dep->ref_count > 0U) dep->ref_count--;
                if (dep->ref_count == 0U && !dep->nodelete
                    && !dep->is_main && !dep->is_ldso
                    && !unloading[dep_idx]) {
                    unloading[dep_idx] = 1U;
                    if (q_tail < LDSO_MAX_OBJECTS) {
                        queue[q_tail++] = dep_idx;
                    }
                }
            }
        }
        ldso_invalidate_resolve_cache(state);
    }
    ldso_lock_release(&state->lock);

    if (pending_count == 0U) return 0;

    // Run destructors outside state->lock so destructors can safely call
    // dlopen/dlsym/dlclose or access TLS without deadlocking.
    for (size_t i = 0; i < pending_count; i++) {
        if (pending[i].run_fini) {
            invoke_fini_functions(pending[i].fini_array,
                                  pending[i].fini_arraysz,
                                  pending[i].fini_fn);
        }
    }

    ldso_lock_acquire(&state->lock);
    for (size_t i = 0; i < pending_count; i++) {
        size_t idx = pending[i].idx;
        if (idx >= state->object_count) continue;
        LdsoObject* obj = &state->objects[idx];
        if (!obj->used || obj->ref_count > 0U || obj->nodelete
            || obj->is_main || obj->is_ldso) {
            continue;
        }
        if (obj->has_tls) {
            ldso_tls_invalidate_object(state, obj);
        }
        if (obj->map_base && obj->map_end > obj->map_base) {
            ldso_unmap_object(obj);
        }
        ld_memset(obj, 0, sizeof(*obj));
        state->dlpi_subs++;
    }
    while (state->object_count > 0U
           && !state->objects[state->object_count - 1U].used) {
        state->object_count--;
    }
    ldso_invalidate_resolve_cache(state);
    ldso_lock_release(&state->lock);
    return 0;
}

#ifndef LDSO_HOST_TEST
static void rollback_dlopen_objects(
        LdsoState* state,
        const uint8_t was_used[LDSO_MAX_OBJECTS],
        const uint32_t prev_ref_count[LDSO_MAX_OBJECTS],
        const uint8_t prev_global[LDSO_MAX_OBJECTS],
        const uint8_t prev_nodelete[LDSO_MAX_OBJECTS],
        size_t prev_count,
        size_t prev_tls_used,
        uint64_t prev_tls_next_modid) {
    size_t cur_tls_used = state->tls_used_above_tp;
    for (size_t i = 0; i < state->object_count; i++) {
        if (!was_used[i] && state->objects[i].used) {
            if (state->objects[i].has_tls) {
                ldso_tls_invalidate_object(state, &state->objects[i]);
            }
            ldso_unmap_object(&state->objects[i]);
            ld_memset(&state->objects[i], 0, sizeof(LdsoObject));
        } else if (was_used[i] && state->objects[i].used) {
            state->objects[i].ref_count = prev_ref_count[i];
            state->objects[i].global = prev_global[i];
            state->objects[i].nodelete = prev_nodelete[i];
        }
    }
    if (state->tls_tp && cur_tls_used > prev_tls_used
        && cur_tls_used <= state->tls_cap_above_tp) {
        ld_memset((void*)(state->tls_tp + prev_tls_used), 0,
                  cur_tls_used - prev_tls_used);
    }
    state->tls_used_above_tp = prev_tls_used;
    state->tls_next_modid = prev_tls_next_modid;
    while (state->object_count > prev_count
           && !state->objects[state->object_count - 1U].used) {
        state->object_count--;
    }
    ldso_invalidate_resolve_cache(state);
}

__attribute__((visibility("default")))
void* dlopen(const char* filename, int flags) {
    LdsoState* state = g_dlfcn_state;
    if (!state) return NULL;

    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    ldso_lock_acquire(&state->lock);

    if (!filename) {
        state->objects[0].ref_count++;
        void* main_handle = &state->objects[0];
        ldso_lock_release(&state->lock);
        return main_handle;
    }

    if ((flags & RTLD_NOLOAD) != 0) {
        LdsoObject* existing = ldso_find_loaded(state, filename);
        if (!existing) {
            ldso_lock_release(&state->lock);
            return NULL;
        }
        existing->ref_count++;
        if ((flags & RTLD_GLOBAL) != 0 && !existing->global) {
            existing->global = 1;
            ldso_invalidate_resolve_cache(state);
        }
        if ((flags & RTLD_NODELETE) != 0) {
            existing->nodelete = 1;
        }
        ldso_lock_release(&state->lock);
        return existing;
    }

    // Fast path: library already loaded — avoid rollback snapshot & full reloc scan.
    {
        LdsoObject* existing = ldso_find_loaded(state, filename);
        if (existing) {
            existing->ref_count++;
            if ((flags & RTLD_GLOBAL) != 0 && !existing->global) {
                existing->global = 1;
                ldso_invalidate_resolve_cache(state);
            }
            if ((flags & RTLD_NODELETE) != 0) {
                existing->nodelete = 1;
            }
            ldso_lock_release(&state->lock);
            return existing;
        }
    }

    const LdsoObject* requester = &state->objects[0];
    for (size_t i = 0; i < state->object_count; i++) {
        if (object_contains_addr(&state->objects[i], caller_pc)) {
            requester = &state->objects[i];
            break;
        }
    }

    int global = (flags & RTLD_GLOBAL) != 0;
    size_t prev_count = state->object_count;
    size_t prev_tls_used = state->tls_used_above_tp;
    uint64_t prev_tls_next_modid = state->tls_next_modid;
    uint8_t was_used[LDSO_MAX_OBJECTS];
    uint32_t prev_ref_count[LDSO_MAX_OBJECTS];
    uint8_t prev_global[LDSO_MAX_OBJECTS];
    uint8_t prev_nodelete[LDSO_MAX_OBJECTS];
    ld_memset(was_used, 0, sizeof(was_used));
    ld_memset(prev_ref_count, 0, sizeof(prev_ref_count));
    ld_memset(prev_global, 0, sizeof(prev_global));
    ld_memset(prev_nodelete, 0, sizeof(prev_nodelete));
    for (size_t i = 0; i < prev_count; i++) {
        if (state->objects[i].used) {
            was_used[i] = 1;
            prev_ref_count[i] = state->objects[i].ref_count;
            prev_global[i] = (uint8_t)(state->objects[i].global ? 1U : 0U);
            prev_nodelete[i] = (uint8_t)(state->objects[i].nodelete ? 1U : 0U);
        }
    }

    LdsoObject* loaded = NULL;
    if (ldso_load_library(state, filename, requester, global, &loaded) < 0) {
        rollback_dlopen_objects(state, was_used, prev_ref_count, prev_global,
                                prev_nodelete, prev_count, prev_tls_used,
                                prev_tls_next_modid);
        ldso_lock_release(&state->lock);
        return NULL;
    }
    if ((flags & RTLD_NODELETE) != 0 && loaded) {
        loaded->nodelete = 1;
    }
    if (ldso_relocate_and_protect_from(state, 0) < 0) {
        rollback_dlopen_objects(state, was_used, prev_ref_count, prev_global,
                                prev_nodelete, prev_count, prev_tls_used,
                                prev_tls_next_modid);
        ldso_lock_release(&state->lock);
        return NULL;
    }
    ldso_lock_release(&state->lock);

    ldso_run_init_arrays(state, 0);
    return loaded;
}

__attribute__((visibility("default")))
void* dlsym(void* handle, const char* symbol) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !symbol) return NULL;
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    uint64_t addr = 0;

    ldso_lock_acquire(&state->lock);

    if (handle == RTLD_DEFAULT) {
        if (ldso_resolve_symbol(state, &state->objects[0], symbol, 0,
                                &addr, NULL, NULL) == 0) {
            ldso_lock_release(&state->lock);
            return (void*)(uintptr_t)addr;
        }
        ld_set_error(state, "symbol not found: ", symbol);
        ldso_lock_release(&state->lock);
        return NULL;
    }
    if (handle == RTLD_NEXT) {
        size_t start_idx = 0;
        for (size_t i = 0; i < state->object_count; i++) {
            if (object_contains_addr(&state->objects[i], caller_pc)) {
                start_idx = i + 1U;
                break;
            }
        }
        uint32_t gnu_hash = ldso_gnu_hash(symbol);
        int sysv_ready = 0;
        uint32_t sysv_hash = 0;
        int found_weak = 0;
        uint64_t weak_addr = 0;
        for (size_t i = start_idx; i < state->object_count; i++) {
            const LdsoObject* cand = &state->objects[i];
            if (!cand->used || !cand->global) continue;
            const LdsoElf64Sym* sym = NULL;
            if (ldso_lookup_in_object_hashed(cand, symbol, gnu_hash,
                                             &sysv_ready, &sysv_hash,
                                             &addr, &sym) == 0) {
                if (sym && ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
                    if (!found_weak) {
                        found_weak = 1;
                        weak_addr = addr;
                    }
                } else {
                    ldso_lock_release(&state->lock);
                    return (void*)(uintptr_t)addr;
                }
            }
        }
        if (found_weak) {
            ldso_lock_release(&state->lock);
            return (void*)(uintptr_t)weak_addr;
        }
        ld_set_error(state, "symbol not found: ", symbol);
        ldso_lock_release(&state->lock);
        return NULL;
    }

    const LdsoObject* obj = find_object_handle(state, handle);
    if (!obj) {
        ld_set_error(state, "invalid dlopen handle", "");
        ldso_lock_release(&state->lock);
        return NULL;
    }
    uint32_t gnu_hash = ldso_gnu_hash(symbol);
    int sysv_ready = 0;
    uint32_t sysv_hash = 0;
    if (ldso_lookup_in_object_hashed(obj, symbol, gnu_hash,
                                     &sysv_ready, &sysv_hash,
                                     &addr, NULL) == 0) {
        ldso_lock_release(&state->lock);
        return (void*)(uintptr_t)addr;
    }
    uint8_t visited[LDSO_MAX_OBJECTS];
    size_t queue[LDSO_MAX_OBJECTS];
    ld_memset(visited, 0, sizeof(visited));
    size_t head = 0;
    size_t tail = 0;
    size_t root_idx = (size_t)(obj - state->objects);
    visited[root_idx] = 1;
    queue[tail++] = root_idx;
    while (head < tail) {
        const LdsoObject* cur = &state->objects[queue[head++]];
        if (cur->dep_count > 0U) {
            for (size_t i = 0; i < cur->dep_count; i++) {
                size_t dep_idx = cur->dep_indices[i];
                if (dep_idx >= state->object_count) continue;
                const LdsoObject* dep = &state->objects[dep_idx];
                if (!dep->used) continue;
                if (ldso_lookup_in_object_hashed(dep, symbol, gnu_hash,
                                                 &sysv_ready, &sysv_hash,
                                                 &addr, NULL) == 0) {
                    ldso_lock_release(&state->lock);
                    return (void*)(uintptr_t)addr;
                }
                if (!visited[dep_idx]) {
                    visited[dep_idx] = 1;
                    queue[tail++] = dep_idx;
                }
            }
        } else {
            for (size_t i = 0; i < cur->needed_count; i++) {
                LdsoObject* dep = ldso_find_loaded(state, cur->needed[i]);
                if (!dep) continue;
                if (ldso_lookup_in_object_hashed(dep, symbol, gnu_hash,
                                                 &sysv_ready, &sysv_hash,
                                                 &addr, NULL) == 0) {
                    ldso_lock_release(&state->lock);
                    return (void*)(uintptr_t)addr;
                }
                size_t dep_idx = (size_t)(dep - state->objects);
                if (dep_idx < state->object_count && !visited[dep_idx]) {
                    visited[dep_idx] = 1;
                    queue[tail++] = dep_idx;
                }
            }
        }
    }
    ld_set_error(state, "symbol not found: ", symbol);
    ldso_lock_release(&state->lock);
    return NULL;
}

__attribute__((visibility("default")))
int dlclose(void* handle) {
    return ldso_dlclose_state(g_dlfcn_state, handle);
}

__attribute__((visibility("default")))
char* dlerror(void) {
    LdsoState* state = g_dlfcn_state;
    if (!state) return NULL;
    return ld_get_error(state);
}

static int object_contains_addr(const LdsoObject* obj, uintptr_t target) {
    if (!obj || !obj->used) return 0;
    for (size_t s = 0; s < obj->segment_count; s++) {
        uintptr_t start = obj->segments[s].start;
        size_t len = obj->segments[s].len;
        if (target >= start && target - start < len) return 1;
    }
    return 0;
}

__attribute__((visibility("default")))
int dladdr(const void* addr, Dl_info* info) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !addr || !info) return 0;
    uintptr_t target = (uintptr_t)addr;

    ldso_lock_acquire(&state->lock);
    const LdsoObject* match_obj = NULL;
    for (size_t i = 0; i < state->object_count; i++) {
        if (object_contains_addr(&state->objects[i], target)) {
            match_obj = &state->objects[i];
            break;
        }
    }
    if (!match_obj) {
        ldso_lock_release(&state->lock);
        return 0;
    }

    info->dli_fname = match_obj->path;
    info->dli_fbase = (void*)match_obj->load_bias;
    info->dli_sname = NULL;
    info->dli_saddr = NULL;

    if (!match_obj->symtab || !match_obj->strtab || match_obj->strsz == 0U) {
        ldso_lock_release(&state->lock);
        return 1;
    }
    size_t nsyms = match_obj->sym_count;
    uintptr_t best_addr = 0;
    const char* best_name = NULL;

    for (size_t i = 1; i < nsyms; i++) {
        const LdsoElf64Sym* sym = &match_obj->symtab[i];
        if (sym->st_shndx == SHN_UNDEF || sym->st_value == 0) continue;
        uint8_t bind = ELF64_ST_BIND(sym->st_info);
        if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
        if (ELF64_ST_TYPE(sym->st_info) == STT_TLS) continue;
        if ((size_t)sym->st_name >= match_obj->strsz) continue;

        uintptr_t sym_addr = 0;
        if (__builtin_add_overflow(match_obj->load_bias,
                                   (uintptr_t)sym->st_value, &sym_addr)) {
            continue;
        }
        if (sym_addr > target) continue;
        if (sym->st_size > 0 && target - sym_addr >= sym->st_size) continue;
        if (!best_name || sym_addr > best_addr) {
            best_addr = sym_addr;
            best_name = match_obj->strtab + sym->st_name;
        }
    }

    if (best_name) {
        info->dli_sname = best_name;
        info->dli_saddr = (void*)best_addr;
    }
    ldso_lock_release(&state->lock);
    return 1;
}

typedef struct {
    uintptr_t dlpi_addr;
    const char* dlpi_name;
    const LdsoElf64Phdr* dlpi_phdr;
    uint16_t dlpi_phnum;
    unsigned long long int dlpi_adds;
    unsigned long long int dlpi_subs;
    size_t dlpi_tls_modid;
    void* dlpi_tls_data;
} LdsoDlPhdrInfo;

__attribute__((visibility("default")))
int dl_iterate_phdr(int (*callback)(LdsoDlPhdrInfo*, size_t, void*), void* data) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !callback) return 0;
    int rc = 0;
    ldso_lock_acquire(&state->lock);
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->phdr || obj->phnum == 0) continue;
        LdsoDlPhdrInfo info = {
            .dlpi_addr = obj->load_bias,
            .dlpi_name = obj->is_main ? "" : obj->path,
            .dlpi_phdr = obj->phdr,
            .dlpi_phnum = obj->phnum,
            .dlpi_adds = state->dlpi_adds ? state->dlpi_adds
                : (unsigned long long int)state->object_count,
            .dlpi_subs = (unsigned long long int)state->dlpi_subs,
            .dlpi_tls_modid = (size_t)obj->tls_modid,
            .dlpi_tls_data = NULL,
        };
        rc = callback(&info, sizeof(info), data);
        if (rc != 0) break;
    }
    ldso_lock_release(&state->lock);
    return rc;
}

__attribute__((visibility("default")))
void _dl_fini(void) {
    LdsoState* state = g_dlfcn_state;
    if (!state) return;

    ldso_lock_acquire(&state->lock);
    size_t count = state->object_count;
    ldso_lock_release(&state->lock);

    for (size_t i = count; i-- > 0;) {
        const uintptr_t* fini_array = NULL;
        size_t fini_arraysz = 0;
        uintptr_t fini_fn = 0;
        int run_fini = 0;

        ldso_lock_acquire(&state->lock);
        if (i < state->object_count) {
            LdsoObject* obj = &state->objects[i];
            if (obj->used && obj->initialized && !obj->fini_run && !obj->is_ldso) {
                obj->fini_run = 1;
                fini_array = obj->fini_array;
                fini_arraysz = obj->fini_arraysz;
                fini_fn = obj->fini_fn;
                run_fini = 1;
            }
        }
        ldso_lock_release(&state->lock);

        if (run_fini) {
            invoke_fini_functions(fini_array, fini_arraysz, fini_fn);
        }
    }
}
#endif
