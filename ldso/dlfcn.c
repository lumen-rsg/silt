#include "ldso_internal.h"

#include <dlfcn.h>

static LdsoState* g_dlfcn_state;

static int object_contains_addr(const LdsoObject* obj, uintptr_t target);

void ldso_register_dlfcn_state(LdsoState* state) {
    g_dlfcn_state = state;
}

LdsoState* ldso_get_dlfcn_state(void) {
    return g_dlfcn_state;
}

static void run_init_recursive(LdsoState* state, size_t idx,
                               uint8_t visiting[LDSO_MAX_OBJECTS]) {
    if (idx >= state->object_count) return;
    LdsoObject* obj = &state->objects[idx];
    if (!obj->used || obj->initialized || obj->is_ldso || visiting[idx]) return;
    visiting[idx] = 1;
    for (size_t n = 0; n < obj->needed_count; n++) {
        LdsoObject* dep = ldso_find_loaded(state, obj->needed[n]);
        if (dep) {
            size_t dep_idx = (size_t)(dep - state->objects);
            run_init_recursive(state, dep_idx, visiting);
        }
    }
    obj->initialized = 1;
    if (obj->init_array && obj->init_arraysz > 0) {
        size_t count = obj->init_arraysz / sizeof(uintptr_t);
        for (size_t fn_idx = 0; fn_idx < count; fn_idx++) {
            typedef void (*InitFn)(void);
            InitFn fn = (InitFn)obj->init_array[fn_idx];
            if (fn && (uintptr_t)fn != (uintptr_t)-1) fn();
        }
    }
    visiting[idx] = 0;
}

void ldso_run_init_arrays(LdsoState* state, size_t first_index) {
    if (!state) return;
    uint8_t visiting[LDSO_MAX_OBJECTS];
    ld_memset(visiting, 0, sizeof(visiting));
    for (size_t i = state->object_count; i > first_index; i--) {
        run_init_recursive(state, i - 1U, visiting);
    }
}

__attribute__((visibility("default")))
void _dl_run_init_arrays(void) {
    if (g_dlfcn_state) ldso_run_init_arrays(g_dlfcn_state, 0);
}

void ldso_run_fini_array(LdsoObject* obj) {
    if (!obj || !obj->used || !obj->initialized || obj->is_ldso) return;
    obj->initialized = 0;
    if (!obj->fini_array || obj->fini_arraysz == 0) return;
    size_t count = obj->fini_arraysz / sizeof(uintptr_t);
    for (size_t idx = count; idx > 0; idx--) {
        typedef void (*FiniFn)(void);
        FiniFn fn = (FiniFn)obj->fini_array[idx - 1U];
        if (fn && (uintptr_t)fn != (uintptr_t)-1) fn();
    }
}

static void rollback_dlopen_objects(LdsoState* state,
                                    const uint8_t was_used[LDSO_MAX_OBJECTS],
                                    size_t prev_count) {
    for (size_t i = 0; i < state->object_count; i++) {
        if (!was_used[i] && state->objects[i].used) {
            ldso_unmap_object(&state->objects[i]);
            ld_memset(&state->objects[i], 0, sizeof(LdsoObject));
        }
    }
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
    if (!filename) return &state->objects[0];

    if ((flags & RTLD_NOLOAD) != 0) {
        LdsoObject* existing = ldso_find_loaded(state, filename);
        if (!existing) return NULL;
        existing->ref_count++;
        if ((flags & RTLD_GLOBAL) != 0 && !existing->global) {
            existing->global = 1;
            ldso_invalidate_resolve_cache(state);
        }
        return existing;
    }

    int global = (flags & RTLD_GLOBAL) != 0;
    size_t prev_count = state->object_count;
    uint8_t was_used[LDSO_MAX_OBJECTS];
    ld_memset(was_used, 0, sizeof(was_used));
    for (size_t i = 0; i < prev_count; i++) {
        if (state->objects[i].used) was_used[i] = 1;
    }

    LdsoObject* loaded = NULL;
    if (ldso_load_library(state, filename, state->objects[0].runpath,
                          global, &loaded) < 0) {
        rollback_dlopen_objects(state, was_used, prev_count);
        return NULL;
    }
    if (ldso_relocate_and_protect_from(state, 0) < 0) {
        rollback_dlopen_objects(state, was_used, prev_count);
        return NULL;
    }
    ldso_run_init_arrays(state, 0);
    return loaded;
}

__attribute__((visibility("default")))
void* dlsym(void* handle, const char* symbol) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !symbol) return NULL;
    uint64_t addr = 0;
    if (handle == RTLD_DEFAULT) {
        if (ldso_resolve_symbol(state, &state->objects[0], symbol, 0,
                                &addr, NULL, NULL) == 0) {
            return (void*)(uintptr_t)addr;
        }
        ld_set_error(state, "symbol not found: ", symbol);
        return NULL;
    }
    if (handle == RTLD_NEXT) {
        uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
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
                    return (void*)(uintptr_t)addr;
                }
            }
        }
        if (found_weak) return (void*)(uintptr_t)weak_addr;
        ld_set_error(state, "symbol not found: ", symbol);
        return NULL;
    }
    const LdsoObject* obj = (const LdsoObject*)handle;
    if (obj < state->objects || obj >= state->objects + LDSO_MAX_OBJECTS
        || !obj->used) {
        ld_set_error(state, "invalid dlopen handle", "");
        return NULL;
    }
    uint32_t gnu_hash = ldso_gnu_hash(symbol);
    int sysv_ready = 0;
    uint32_t sysv_hash = 0;
    if (ldso_lookup_in_object_hashed(obj, symbol, gnu_hash,
                                     &sysv_ready, &sysv_hash,
                                     &addr, NULL) == 0) {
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
        for (size_t i = 0; i < cur->needed_count; i++) {
            LdsoObject* dep = ldso_find_loaded(state, cur->needed[i]);
            if (!dep) continue;
            if (ldso_lookup_in_object_hashed(dep, symbol, gnu_hash,
                                             &sysv_ready, &sysv_hash,
                                             &addr, NULL) == 0) {
                return (void*)(uintptr_t)addr;
            }
            size_t dep_idx = (size_t)(dep - state->objects);
            if (dep_idx < state->object_count && !visited[dep_idx]) {
                visited[dep_idx] = 1;
                queue[tail++] = dep_idx;
            }
        }
    }
    ld_set_error(state, "symbol not found: ", symbol);
    return NULL;
}

__attribute__((visibility("default")))
int dlclose(void* handle) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !handle) return -1;
    LdsoObject* obj = (LdsoObject*)handle;
    if (obj < state->objects || obj >= state->objects + LDSO_MAX_OBJECTS
        || !obj->used) {
        ld_set_error(state, "invalid dlopen handle", "");
        return -1;
    }
    if (obj->ref_count > 0) obj->ref_count--;
    if (!obj->is_main && !obj->is_ldso && obj->ref_count == 0) {
        ldso_run_fini_array(obj);
        // Keep the mapping resident like musl because __cxa_finalize is a no-op
        // and loaded libraries may leave atexit/__cxa_atexit callbacks armed.
        obj->global = 0;
        ldso_invalidate_resolve_cache(state);
    }
    return 0;
}

__attribute__((visibility("default")))
char* dlerror(void) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !state->dlerror_pending) return NULL;
    state->dlerror_pending = 0;
    return state->dlerror_buf;
}

static uint32_t object_symbol_count(const LdsoObject* obj) {
    if (!obj) return 0;
    if (obj->sysv_hash) return obj->sysv_hash[1];
    if (obj->gnu_hash) {
        const uint32_t* h = obj->gnu_hash;
        uint32_t nbuckets = h[0];
        uint32_t symoffset = h[1];
        uint32_t bloom_size = h[2];
        if (nbuckets == 0 || bloom_size == 0) return 0;
        const uint64_t* bloom = (const uint64_t*)(const void*)(h + 4);
        const uint32_t* buckets =
            (const uint32_t*)(const void*)(bloom + bloom_size);
        const uint32_t* chains = buckets + nbuckets;
        uint32_t max_idx = 0;
        for (uint32_t b = 0; b < nbuckets; b++) {
            if (buckets[b] > max_idx) max_idx = buckets[b];
        }
        if (max_idx < symoffset) return symoffset;
        uint32_t idx = max_idx;
        while ((chains[idx - symoffset] & 1U) == 0) {
            idx++;
        }
        return idx + 1U;
    }
    return 0;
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

    const LdsoObject* match_obj = NULL;
    for (size_t i = 0; i < state->object_count; i++) {
        if (object_contains_addr(&state->objects[i], target)) {
            match_obj = &state->objects[i];
            break;
        }
    }
    if (!match_obj) return 0;

    info->dli_fname = match_obj->path;
    info->dli_fbase = (void*)match_obj->load_bias;
    info->dli_sname = NULL;
    info->dli_saddr = NULL;

    if (!match_obj->symtab || !match_obj->strtab) return 1;
    uint32_t nsyms = object_symbol_count(match_obj);
    uintptr_t best_addr = 0;
    const char* best_name = NULL;

    for (uint32_t i = 1; i < nsyms; i++) {
        const LdsoElf64Sym* sym = &match_obj->symtab[i];
        if (sym->st_shndx == SHN_UNDEF || sym->st_value == 0) continue;
        uint8_t bind = ELF64_ST_BIND(sym->st_info);
        if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
        if (ELF64_ST_TYPE(sym->st_info) == STT_TLS) continue;

        uintptr_t sym_addr = match_obj->load_bias + (uintptr_t)sym->st_value;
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
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->phdr || obj->phnum == 0) continue;
        LdsoDlPhdrInfo info = {
            .dlpi_addr = obj->load_bias,
            .dlpi_name = obj->is_main ? "" : obj->path,
            .dlpi_phdr = obj->phdr,
            .dlpi_phnum = obj->phnum,
            .dlpi_adds = state->object_count,
            .dlpi_subs = 0,
            .dlpi_tls_modid = (size_t)obj->tls_modid,
            .dlpi_tls_data = NULL,
        };
        int rc = callback(&info, sizeof(info), data);
        if (rc != 0) return rc;
    }
    return 0;
}

__attribute__((visibility("default")))
void _dl_fini(void) {
    LdsoState* state = g_dlfcn_state;
    if (!state) return;
    for (size_t i = 0; i < state->object_count; i++) {
        ldso_run_fini_array(&state->objects[i]);
    }
}
