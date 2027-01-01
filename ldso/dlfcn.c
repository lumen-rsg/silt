#include "ldso_internal.h"

#ifdef LDSO_HOST_TEST
#include <stdlib.h>
#else
#include "libneva.h"
#include <dlfcn.h>
#endif

#define LDSO_ATEXIT_MAX 4096U

typedef struct {
    void (*cxa_fn)(void*);
    void (*plain_fn)(void);
    void* arg;
    size_t owner_idx;
    uint64_t owner_gen;
    int is_plain;
    int called;
} LdsoAtexitEntry;

#define LDSO_ATEXIT_CHUNK_CAP \
    ((LDSO_PAGE_SIZE - 2U * sizeof(uintptr_t)) / sizeof(LdsoAtexitEntry))

typedef struct LdsoAtexitChunk {
    struct LdsoAtexitChunk* next;
    size_t used;
    LdsoAtexitEntry items[LDSO_ATEXIT_CHUNK_CAP];
} LdsoAtexitChunk;

_Static_assert(sizeof(LdsoAtexitChunk) <= LDSO_PAGE_SIZE,
               "LdsoAtexitChunk must fit in one page");

static LdsoState* g_dlfcn_state;

static int object_contains_addr(const LdsoObject* obj, uintptr_t target) {
    if (!obj || !obj->used) return 0;
    for (size_t s = 0; s < obj->segment_count; s++) {
        uintptr_t start = obj->segments[s].start;
        size_t len = obj->segments[s].len;
        if (target >= start && target - start < len) return 1;
    }
    return 0;
}

static LdsoAtexitChunk* atexit_alloc_chunk(void) {
#ifdef LDSO_HOST_TEST
    return (LdsoAtexitChunk*)calloc(1U, sizeof(LdsoAtexitChunk));
#else
    int64_t mapped = sys_mmap_raw(
        NULL, LDSO_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        NEVA_INVALID_HANDLE, 0);
    if (mapped < (int64_t)USER_MMAP_BASE) return NULL;
    return (LdsoAtexitChunk*)(uintptr_t)mapped;
#endif
}

static void ldso_pin_nodelete_closure_locked(LdsoState* state, size_t root_idx) {
    if (!state || root_idx >= state->object_count
        || !state->objects[root_idx].used) {
        return;
    }
    uint8_t visited[LDSO_MAX_OBJECTS];
    size_t queue[LDSO_MAX_OBJECTS];
    ld_memset(visited, 0, sizeof(visited));
    size_t head = 0, tail = 0;
    visited[root_idx] = 1U;
    queue[tail++] = root_idx;
    while (head < tail) {
        LdsoObject* cur = &state->objects[queue[head++]];
        if (!cur->used) continue;
        cur->nodelete = 1;
        for (size_t d = 0; d < cur->dep_count; d++) {
            size_t dep_idx = cur->dep_indices[d];
            if (dep_idx < state->object_count && state->objects[dep_idx].used
                && !visited[dep_idx]) {
                visited[dep_idx] = 1U;
                queue[tail++] = dep_idx;
            }
        }
    }
}

static LdsoObject* find_owner_object_locked(LdsoState* state, uintptr_t addr) {
    if (!state || addr == 0U) return NULL;
    for (size_t i = 0; i < state->object_count; i++) {
        if (object_contains_addr(&state->objects[i], addr)) {
            return &state->objects[i];
        }
    }
    return NULL;
}

static void ldso_atexit_trampoline(void* raw) {
    LdsoState* state = g_dlfcn_state;
    LdsoAtexitEntry* entry = (LdsoAtexitEntry*)raw;
    if (!state || !entry) return;
    void (*cxa_fn)(void*) = NULL;
    void (*plain_fn)(void) = NULL;
    void* arg = NULL;
    int is_plain = 0;
    ldso_lock_acquire(&state->lock);
    if (!entry->called) {
        entry->called = 1;
        cxa_fn = entry->cxa_fn;
        plain_fn = entry->plain_fn;
        arg = entry->arg;
        is_plain = entry->is_plain;
    }
    ldso_lock_release(&state->lock);
    if (is_plain) {
        if (plain_fn) plain_fn();
    } else {
        if (cxa_fn) cxa_fn(arg);
    }
}

static uintptr_t resolve_real_cxa_atexit_locked(LdsoState* state) {
    if (state->real_cxa_atexit) return state->real_cxa_atexit;
    uint64_t addr = 0;
    if (ldso_resolve_symbol(state, &state->objects[0], "__cxa_atexit", 0,
                            &addr, NULL, NULL) == 0 && addr != 0U) {
        state->real_cxa_atexit = (uintptr_t)addr;
    }
    return state->real_cxa_atexit;
}

static uintptr_t resolve_real_atexit_locked(LdsoState* state) {
    if (state->real_atexit) return state->real_atexit;
    uint64_t addr = 0;
    if (ldso_resolve_symbol(state, &state->objects[0], "atexit", 0,
                            &addr, NULL, NULL) == 0 && addr != 0U) {
        state->real_atexit = (uintptr_t)addr;
    }
    return state->real_atexit;
}

int ldso_cxa_atexit_wrapper(void (*func)(void*), void* arg, void* dso_handle) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !func) return -1;
    typedef int (*RealCxaAtexitFn)(void (*)(void*), void*, void*);

    ldso_lock_acquire(&state->lock);
    uintptr_t real_fn_addr = resolve_real_cxa_atexit_locked(state);
    if (!real_fn_addr) {
        ldso_lock_release(&state->lock);
        return -1;
    }
    LdsoObject* owner = find_owner_object_locked(state, (uintptr_t)dso_handle);
    if (!owner) {
        owner = find_owner_object_locked(state, (uintptr_t)func);
    }
    if (!owner || owner->is_main || owner->is_ldso || owner->nodelete) {
        ldso_lock_release(&state->lock);
        return ((RealCxaAtexitFn)real_fn_addr)(func, arg, dso_handle);
    }

    size_t owner_idx = (size_t)(owner - state->objects);
    uint64_t owner_gen = owner->obj_gen;
    LdsoAtexitEntry* entry = NULL;
    if (state->atexit_count < LDSO_ATEXIT_MAX) {
        LdsoAtexitChunk* chunk = state->atexit_chunks;
        if (!chunk || chunk->used >= LDSO_ATEXIT_CHUNK_CAP) {
            chunk = atexit_alloc_chunk();
            if (chunk) {
                chunk->next = state->atexit_chunks;
                chunk->used = 0U;
                state->atexit_chunks = chunk;
            }
        }
        if (chunk && chunk->used < LDSO_ATEXIT_CHUNK_CAP) {
            entry = &chunk->items[chunk->used++];
            entry->cxa_fn = func;
            entry->plain_fn = NULL;
            entry->arg = arg;
            entry->owner_idx = owner_idx;
            entry->owner_gen = owner_gen;
            entry->is_plain = 0;
            entry->called = 0;
            state->atexit_count++;
        }
    }
    if (!entry) {
        // Pool exhausted or OOM: pin the DSO and its dependencies so exit()
        // can never jump into unmapped memory.
        ldso_pin_nodelete_closure_locked(state, owner_idx);
        ldso_lock_release(&state->lock);
        return ((RealCxaAtexitFn)real_fn_addr)(func, arg, dso_handle);
    }
    ldso_lock_release(&state->lock);

    int rc = ((RealCxaAtexitFn)real_fn_addr)(
        ldso_atexit_trampoline, entry, dso_handle);
    if (rc != 0) {
        ldso_lock_acquire(&state->lock);
        entry->called = 1;
        ldso_lock_release(&state->lock);
    }
    return rc;
}

int ldso_atexit_wrapper(void (*func)(void)) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !func) return -1;
    typedef int (*RealCxaAtexitFn)(void (*)(void*), void*, void*);
    typedef int (*RealAtexitFn)(void (*)(void));

    ldso_lock_acquire(&state->lock);
    uintptr_t real_cxa_addr = resolve_real_cxa_atexit_locked(state);
    uintptr_t real_at_addr = resolve_real_atexit_locked(state);
    LdsoObject* owner = find_owner_object_locked(state, (uintptr_t)func);
    if (!owner || owner->is_main || owner->is_ldso || owner->nodelete) {
        ldso_lock_release(&state->lock);
        if (real_at_addr) return ((RealAtexitFn)real_at_addr)(func);
        return -1;
    }

    size_t owner_idx = (size_t)(owner - state->objects);
    uint64_t owner_gen = owner->obj_gen;
    LdsoAtexitEntry* entry = NULL;
    if (real_cxa_addr && state->atexit_count < LDSO_ATEXIT_MAX) {
        LdsoAtexitChunk* chunk = state->atexit_chunks;
        if (!chunk || chunk->used >= LDSO_ATEXIT_CHUNK_CAP) {
            chunk = atexit_alloc_chunk();
            if (chunk) {
                chunk->next = state->atexit_chunks;
                chunk->used = 0U;
                state->atexit_chunks = chunk;
            }
        }
        if (chunk && chunk->used < LDSO_ATEXIT_CHUNK_CAP) {
            entry = &chunk->items[chunk->used++];
            entry->cxa_fn = NULL;
            entry->plain_fn = func;
            entry->arg = NULL;
            entry->owner_idx = owner_idx;
            entry->owner_gen = owner_gen;
            entry->is_plain = 1;
            entry->called = 0;
            state->atexit_count++;
        }
    }
    if (!entry) {
        ldso_pin_nodelete_closure_locked(state, owner_idx);
        ldso_lock_release(&state->lock);
        if (real_at_addr) return ((RealAtexitFn)real_at_addr)(func);
        return -1;
    }
    ldso_lock_release(&state->lock);

    int rc = ((RealCxaAtexitFn)real_cxa_addr)(
        ldso_atexit_trampoline, entry, NULL);
    if (rc != 0) {
        ldso_lock_acquire(&state->lock);
        entry->called = 1;
        ldso_lock_release(&state->lock);
    }
    return rc;
}

#ifdef LDSO_HOST_TEST
void ldso_atexit_destroy_all(LdsoState* state) {
    if (!state) return;
    LdsoAtexitChunk* c = state->atexit_chunks;
    state->atexit_chunks = NULL;
    state->atexit_count = 0;
    while (c) {
        LdsoAtexitChunk* next = c->next;
        free(c);
        c = next;
    }
}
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
                if (state->init_order_count >= LDSO_MAX_OBJECTS) {
                    size_t kept = 0;
                    for (size_t j = 0; j < state->init_order_count; j++) {
                        LdsoInitRecord rec = state->init_order[j];
                        if (rec.idx < state->object_count
                            && state->objects[rec.idx].used
                            && state->objects[rec.idx].obj_gen == rec.obj_gen) {
                            state->init_order[kept++] = rec;
                        }
                    }
                    state->init_order_count = kept;
                }
                if (state->init_order_count < LDSO_MAX_OBJECTS) {
                    state->init_order[state->init_order_count++] =
                        (LdsoInitRecord){ .idx = idx, .obj_gen = obj->obj_gen };
                }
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
void _dl_fini(void);

static void ldso_register_fini_atexit(LdsoState* state) {
    if (!state) return;
    typedef int (*RealAtexitFn)(void (*)(void));
    ldso_lock_acquire(&state->lock);
    if (state->fini_registered) {
        ldso_lock_release(&state->lock);
        return;
    }
    uintptr_t real_at_addr = resolve_real_atexit_locked(state);
    if (real_at_addr) state->fini_registered = 1;
    ldso_lock_release(&state->lock);
    if (real_at_addr) {
        // Register _dl_fini directly with musl's atexit before any user or
        // DSO constructors run, so LIFO exit runs C++/user atexit handlers
        // first, then _dl_fini runs DT_FINI_ARRAY/DT_FINI in reverse init order.
        (void)((RealAtexitFn)real_at_addr)(_dl_fini);
    }
}

__attribute__((visibility("default")))
void _dl_run_init_arrays(void) {
    if (!g_dlfcn_state) return;
    ldso_register_fini_atexit(g_dlfcn_state);
    ldso_run_init_arrays(g_dlfcn_state, 0);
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
    uint64_t obj_gen;
    const uintptr_t* fini_array;
    size_t fini_arraysz;
    uintptr_t fini_fn;
    int run_fini;
} LdsoPendingUnload;

static int pending_contains_obj(const LdsoPendingUnload* pending,
                                size_t pending_count,
                                size_t idx, uint64_t obj_gen) {
    for (size_t i = 0; i < pending_count; i++) {
        if (pending[i].idx == idx && pending[i].obj_gen == obj_gen) return 1;
    }
    return 0;
}

static void ldso_run_atexit_for_unloading(LdsoState* state,
                                          const LdsoPendingUnload* pending,
                                          size_t pending_count) {
    if (!state || pending_count == 0U) return;
    for (size_t iter = 0; iter < LDSO_ATEXIT_MAX * 2U; iter++) {
        void (*cxa_fn)(void*) = NULL;
        void (*plain_fn)(void) = NULL;
        void* arg = NULL;
        int is_plain = 0;
        int found = 0;

        ldso_lock_acquire(&state->lock);
        for (LdsoAtexitChunk* c = state->atexit_chunks; c && !found;
             c = c->next) {
            for (size_t k = c->used; k-- > 0;) {
                LdsoAtexitEntry* e = &c->items[k];
                if (e->called) continue;
                if (pending_contains_obj(pending, pending_count,
                                         e->owner_idx, e->owner_gen)) {
                    e->called = 1;
                    cxa_fn = e->cxa_fn;
                    plain_fn = e->plain_fn;
                    arg = e->arg;
                    is_plain = e->is_plain;
                    found = 1;
                    break;
                }
            }
        }
        ldso_lock_release(&state->lock);
        if (!found) return;
        if (is_plain) {
            if (plain_fn) plain_fn();
        } else {
            if (cxa_fn) cxa_fn(arg);
        }
    }
    // Pathological self-re-registering destructor: keep DSOs mapped safely.
    ldso_lock_acquire(&state->lock);
    for (size_t i = 0; i < pending_count; i++) {
        size_t idx = pending[i].idx;
        if (idx < state->object_count && state->objects[idx].used
            && state->objects[idx].obj_gen == pending[i].obj_gen) {
            ldso_pin_nodelete_closure_locked(state, idx);
        }
    }
    ldso_lock_release(&state->lock);
}

static uint64_t intercept_dlsym_locked(LdsoState* state, const char* symbol,
                                       uint64_t addr) {
#ifdef LDSO_HOST_TEST
    (void)state;
    (void)symbol;
    return addr;
#else
    if (addr == 0U) return 0U;
    if (ld_strcmp(symbol, "__cxa_atexit") == 0) {
        if (!state->real_cxa_atexit) state->real_cxa_atexit = (uintptr_t)addr;
        return (uint64_t)(uintptr_t)&ldso_cxa_atexit_wrapper;
    }
    if (ld_strcmp(symbol, "atexit") == 0) {
        if (!state->real_atexit) state->real_atexit = (uintptr_t)addr;
        return (uint64_t)(uintptr_t)&ldso_atexit_wrapper;
    }
    return addr;
#endif
}

static uintptr_t dlfcn_current_tp(const LdsoState* state) {
#ifdef LDSO_HOST_TEST
    return state ? state->tls_tp : 0U;
#else
    uintptr_t tp = ldso_arch_get_tp();
    if (!tp && state) tp = state->tls_tp;
    return tp;
#endif
}

void ldso_sync_link_maps(LdsoState* state) {
    if (!state) return;
    LdsoLinkMap* prev = NULL;
    for (size_t i = 0; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used) {
            ld_memset(&obj->link_map, 0, sizeof(obj->link_map));
            continue;
        }
        obj->link_map.l_addr = obj->load_bias;
        obj->link_map.l_name = obj->is_main ? (char*)"" : obj->path;
        obj->link_map.l_ld = obj->dyn;
        obj->link_map.l_prev = prev;
        obj->link_map.l_next = NULL;
        if (prev) prev->l_next = &obj->link_map;
        prev = &obj->link_map;
    }
}

static void collect_dep_closure_mask(LdsoState* state, size_t root_idx,
                                     uint8_t mask[LDSO_MAX_OBJECTS]) {
    ld_memset(mask, 0, LDSO_MAX_OBJECTS);
    if (!state || root_idx >= state->object_count
        || !state->objects[root_idx].used) {
        return;
    }
    size_t queue[LDSO_MAX_OBJECTS];
    size_t head = 0;
    size_t tail = 0;
    mask[root_idx] = 1U;
    queue[tail++] = root_idx;
    while (head < tail) {
        const LdsoObject* cur = &state->objects[queue[head++]];
        if (cur->dep_count > 0U) {
            for (size_t i = 0; i < cur->dep_count; i++) {
                size_t dep_idx = cur->dep_indices[i];
                if (dep_idx < state->object_count
                    && state->objects[dep_idx].used && !mask[dep_idx]) {
                    mask[dep_idx] = 1U;
                    queue[tail++] = dep_idx;
                }
            }
        } else {
            for (size_t i = 0; i < cur->needed_count; i++) {
                LdsoObject* dep = ldso_find_loaded(state, cur->needed[i]);
                if (!dep) continue;
                size_t dep_idx = (size_t)(dep - state->objects);
                if (dep_idx < state->object_count && !mask[dep_idx]) {
                    mask[dep_idx] = 1U;
                    queue[tail++] = dep_idx;
                }
            }
        }
    }
}

void* ldso_dlsym_state(LdsoState* state, void* handle, const char* symbol,
                       const char* version, uintptr_t caller_pc) {
    if (!state || !symbol) return NULL;
    LdsoSymVersion ver_storage;
    const LdsoSymVersion* ver_ptr = NULL;
    if (version) {
        ver_storage = (LdsoSymVersion){
            .name = version,
            .hash = ldso_sysv_hash(version),
            .hidden = 0U,
        };
        ver_ptr = &ver_storage;
    }

    uint64_t addr = 0;
    ldso_lock_acquire(&state->lock);

    if (handle == RTLD_DEFAULT) {
        if (ldso_resolve_symbol_versioned(state, &state->objects[0], symbol,
                                          ver_ptr, 0, &addr, NULL, NULL) == 0) {
            addr = intercept_dlsym_locked(state, symbol, addr);
            ldso_lock_release(&state->lock);
            return (void*)(uintptr_t)addr;
        }
        ld_set_error(state, "symbol not found: ", symbol);
        ldso_lock_release(&state->lock);
        return NULL;
    }

    if (handle == RTLD_NEXT) {
        size_t start_idx = 0;
        const LdsoObject* caller_obj = NULL;
        size_t caller_idx = 0;
        for (size_t i = 0; i < state->object_count; i++) {
            if (object_contains_addr(&state->objects[i], caller_pc)) {
                caller_obj = &state->objects[i];
                caller_idx = i;
                start_idx = i + 1U;
                break;
            }
        }
        uint8_t caller_closure[LDSO_MAX_OBJECTS];
        int has_local_closure = 0;
        if (caller_obj && !caller_obj->global) {
            collect_dep_closure_mask(state, caller_idx, caller_closure);
            caller_closure[caller_idx] = 0U;
            has_local_closure = 1;
        }

        uint32_t gnu_hash = ldso_gnu_hash(symbol);
        int sysv_ready = 0;
        uint32_t sysv_hash = 0;
        int found_weak = 0;
        uint64_t weak_addr = 0;

        for (size_t i = start_idx; i < state->object_count; i++) {
            const LdsoObject* cand = &state->objects[i];
            if (!cand->used || cand == caller_obj) continue;
            if (!cand->global && (!has_local_closure || !caller_closure[i])) {
                continue;
            }
            const LdsoElf64Sym* sym = NULL;
            if (ldso_lookup_in_object_hashed_ver(cand, symbol, ver_ptr,
                                                 gnu_hash, &sysv_ready,
                                                 &sysv_hash, &addr,
                                                 &sym) == 0) {
                if (sym && ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
                    if (!found_weak) {
                        found_weak = 1;
                        weak_addr = addr;
                    }
                } else {
                    addr = intercept_dlsym_locked(state, symbol, addr);
                    ldso_lock_release(&state->lock);
                    return (void*)(uintptr_t)addr;
                }
            }
        }
        // Handle RTLD_LOCAL dependencies that reused a slot index < caller_idx.
        if (has_local_closure) {
            for (size_t i = 0; i < caller_idx; i++) {
                const LdsoObject* cand = &state->objects[i];
                if (!cand->used || cand->global || !caller_closure[i]) continue;
                const LdsoElf64Sym* sym = NULL;
                if (ldso_lookup_in_object_hashed_ver(cand, symbol, ver_ptr,
                                                     gnu_hash, &sysv_ready,
                                                     &sysv_hash, &addr,
                                                     &sym) == 0) {
                    if (sym && ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
                        if (!found_weak) {
                            found_weak = 1;
                            weak_addr = addr;
                        }
                    } else {
                        addr = intercept_dlsym_locked(state, symbol, addr);
                        ldso_lock_release(&state->lock);
                        return (void*)(uintptr_t)addr;
                    }
                }
            }
        }
        if (found_weak) {
            weak_addr = intercept_dlsym_locked(state, symbol, weak_addr);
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
    if (obj->is_main) {
        // POSIX: dlopen(NULL, ...) returns a handle to the global symbol object,
        // including all RTLD_GLOBAL shared libraries loaded at startup or later.
        if (ldso_resolve_symbol_versioned(state, obj, symbol, ver_ptr, 0,
                                          &addr, NULL, NULL) == 0) {
            addr = intercept_dlsym_locked(state, symbol, addr);
            ldso_lock_release(&state->lock);
            return (void*)(uintptr_t)addr;
        }
        ld_set_error(state, "symbol not found: ", symbol);
        ldso_lock_release(&state->lock);
        return NULL;
    }

    uint32_t gnu_hash = ldso_gnu_hash(symbol);
    int sysv_ready = 0;
    uint32_t sysv_hash = 0;
    int found_weak = 0;
    uint64_t weak_addr = 0;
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
        if (!cur->used) continue;
        const LdsoElf64Sym* sym = NULL;
        if (ldso_lookup_in_object_hashed_ver(cur, symbol, ver_ptr, gnu_hash,
                                             &sysv_ready, &sysv_hash,
                                             &addr, &sym) == 0) {
            if (sym && ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
                if (!found_weak) {
                    found_weak = 1;
                    weak_addr = addr;
                }
            } else {
                addr = intercept_dlsym_locked(state, symbol, addr);
                ldso_lock_release(&state->lock);
                return (void*)(uintptr_t)addr;
            }
        }
        if (cur->dep_count > 0U) {
            for (size_t i = 0; i < cur->dep_count; i++) {
                size_t dep_idx = cur->dep_indices[i];
                if (dep_idx < state->object_count
                    && state->objects[dep_idx].used && !visited[dep_idx]) {
                    visited[dep_idx] = 1;
                    queue[tail++] = dep_idx;
                }
            }
        } else {
            for (size_t i = 0; i < cur->needed_count; i++) {
                LdsoObject* dep = ldso_find_loaded(state, cur->needed[i]);
                if (!dep) continue;
                size_t dep_idx = (size_t)(dep - state->objects);
                if (dep_idx < state->object_count && !visited[dep_idx]) {
                    visited[dep_idx] = 1;
                    queue[tail++] = dep_idx;
                }
            }
        }
    }
    if (found_weak) {
        weak_addr = intercept_dlsym_locked(state, symbol, weak_addr);
        ldso_lock_release(&state->lock);
        return (void*)(uintptr_t)weak_addr;
    }
    ld_set_error(state, "symbol not found: ", symbol);
    ldso_lock_release(&state->lock);
    return NULL;
}

int ldso_dlinfo_state(LdsoState* state, void* handle, int request, void* info) {
    if (!state || !handle || !info) {
        if (state) ld_set_error(state, "invalid dlinfo argument", "");
        return -1;
    }
    ldso_lock_acquire(&state->lock);
    LdsoObject* obj = find_object_handle(state, handle);
    if (!obj) {
        ld_set_error(state, "invalid dlopen handle", "");
        ldso_lock_release(&state->lock);
        return -1;
    }

    int rc = 0;
    switch (request) {
        case RTLD_DI_LMID:
            *(long*)info = 0L;
            break;
        case RTLD_DI_LINKMAP:
            ldso_sync_link_maps(state);
            *(LdsoLinkMap**)info = &obj->link_map;
            break;
        case RTLD_DI_ORIGIN: {
            const char* last_slash = NULL;
            for (const char* p = obj->path; *p; p++) {
                if (*p == '/') last_slash = p;
            }
            if (!last_slash) {
                ld_set_error(state, "cannot determine object origin", "");
                rc = -1;
            } else {
                size_t dir_len = (last_slash == obj->path)
                    ? 1U : (size_t)(last_slash - obj->path);
                ld_memcpy(info, obj->path, dir_len);
                ((char*)info)[dir_len] = '\0';
            }
            break;
        }
        case RTLD_DI_TLS_MODID:
            *(size_t*)info = (size_t)obj->tls_modid;
            break;
        case RTLD_DI_TLS_DATA: {
            uintptr_t tp = dlfcn_current_tp(state);
            *(void**)info = ldso_tls_peek_addr_locked(state, tp, obj);
            break;
        }
        default:
            ld_set_error(state, "unsupported dlinfo request", "");
            rc = -1;
            break;
    }

    ldso_lock_release(&state->lock);
    return rc;
}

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
                    .obj_gen = cur->obj_gen,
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

    // Run per-DSO __cxa_atexit / atexit destructors in reverse registration
    // order before DT_FINI_ARRAY and before unmapping (Itanium __cxa_finalize).
    ldso_run_atexit_for_unloading(state, pending, pending_count);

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
        if (!obj->used || obj->obj_gen != pending[i].obj_gen
            || obj->ref_count > 0U || obj->nodelete
            || obj->is_main || obj->is_ldso) {
            continue;
        }
        if (obj->has_tls) {
            ldso_tls_invalidate_object(state, obj);
        }
        ldso_tls_free_object_descs(obj);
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
    ldso_sync_link_maps(state);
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
        uint64_t prev_tls_next_modid,
        uint64_t prev_dlpi_adds) {
    size_t cur_tls_used = state->tls_used_above_tp;
    for (size_t i = 0; i < state->object_count; i++) {
        if (!was_used[i] && state->objects[i].used) {
            if (state->objects[i].has_tls) {
                ldso_tls_invalidate_object(state, &state->objects[i]);
            }
            ldso_tls_free_object_descs(&state->objects[i]);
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
    state->dlpi_adds = prev_dlpi_adds;
    while (state->object_count > prev_count
           && !state->objects[state->object_count - 1U].used) {
        state->object_count--;
    }
    ldso_sync_link_maps(state);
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
        if ((flags & RTLD_GLOBAL) != 0) {
            ldso_promote_global(state, existing);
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
            if ((flags & RTLD_GLOBAL) != 0) {
                ldso_promote_global(state, existing);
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
    uint64_t prev_dlpi_adds = state->dlpi_adds;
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
                                prev_tls_next_modid, prev_dlpi_adds);
        ldso_lock_release(&state->lock);
        return NULL;
    }
    if ((flags & RTLD_NODELETE) != 0 && loaded) {
        loaded->nodelete = 1;
    }
    if (ldso_relocate_and_protect_from(state, 0) < 0) {
        rollback_dlopen_objects(state, was_used, prev_ref_count, prev_global,
                                prev_nodelete, prev_count, prev_tls_used,
                                prev_tls_next_modid, prev_dlpi_adds);
        ldso_lock_release(&state->lock);
        return NULL;
    }
    ldso_sync_link_maps(state);
    ldso_lock_release(&state->lock);

    ldso_run_init_arrays(state, 0);
    return loaded;
}

__attribute__((visibility("default")))
void* dlsym(void* handle, const char* symbol) {
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    return ldso_dlsym_state(g_dlfcn_state, handle, symbol, NULL, caller_pc);
}

__attribute__((visibility("default")))
void* dlvsym(void* handle, const char* symbol, const char* version) {
    uintptr_t caller_pc = (uintptr_t)__builtin_return_address(0);
    return ldso_dlsym_state(g_dlfcn_state, handle, symbol, version, caller_pc);
}

__attribute__((visibility("default")))
int dlinfo(void* handle, int request, void* info) {
    return ldso_dlinfo_state(g_dlfcn_state, handle, request, info);
}

__attribute__((visibility("default")))
const uintptr_t* _dl_get_auxv(void) {
    return g_dlfcn_state ? g_dlfcn_state->auxv : NULL;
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
    uintptr_t tp = dlfcn_current_tp(state);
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
            .dlpi_tls_data = ldso_tls_peek_addr_locked(state, tp, obj),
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

    LdsoInitRecord order[LDSO_MAX_OBJECTS];
    size_t order_count = 0;
    ldso_lock_acquire(&state->lock);
    order_count = state->init_order_count;
    if (order_count > LDSO_MAX_OBJECTS) order_count = LDSO_MAX_OBJECTS;
    if (order_count > 0U) {
        ld_memcpy(order, state->init_order, order_count * sizeof(LdsoInitRecord));
    }
    size_t count = state->object_count;
    ldso_lock_release(&state->lock);

    // Run destructors in reverse initialization order first.
    for (size_t k = order_count; k-- > 0;) {
        const uintptr_t* fini_array = NULL;
        size_t fini_arraysz = 0;
        uintptr_t fini_fn = 0;
        int run_fini = 0;

        ldso_lock_acquire(&state->lock);
        size_t idx = order[k].idx;
        if (idx < state->object_count) {
            LdsoObject* obj = &state->objects[idx];
            if (obj->used && obj->obj_gen == order[k].obj_gen
                && obj->initialized && !obj->fini_run && !obj->is_ldso
                && ld_strcmp(obj->soname, "libmusl_silt.so.1") != 0) {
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

    // Fallback sweep for any remaining initialized objects not in init_order.
    for (size_t i = count; i-- > 0;) {
        const uintptr_t* fini_array = NULL;
        size_t fini_arraysz = 0;
        uintptr_t fini_fn = 0;
        int run_fini = 0;

        ldso_lock_acquire(&state->lock);
        if (i < state->object_count) {
            LdsoObject* obj = &state->objects[i];
            if (obj->used && obj->initialized && !obj->fini_run && !obj->is_ldso
                && ld_strcmp(obj->soname, "libmusl_silt.so.1") != 0) {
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
