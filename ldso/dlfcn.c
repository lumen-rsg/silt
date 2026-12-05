#include "ldso_internal.h"

#include <dlfcn.h>

static LdsoState* g_dlfcn_state;

void ldso_register_dlfcn_state(LdsoState* state) {
    g_dlfcn_state = state;
}

void ldso_run_init_arrays(LdsoState* state, size_t first_index) {
    if (!state) return;
    for (size_t i = state->object_count; i > first_index; i--) {
        LdsoObject* obj = &state->objects[i - 1U];
        if (!obj->used || obj->initialized || obj->is_ldso) continue;
        obj->initialized = 1;
        if (!obj->init_array || obj->init_arraysz == 0) continue;
        size_t count = obj->init_arraysz / sizeof(uintptr_t);
        for (size_t fn_idx = 0; fn_idx < count; fn_idx++) {
            typedef void (*InitFn)(void);
            InitFn fn = (InitFn)obj->init_array[fn_idx];
            if (fn && (uintptr_t)fn != (uintptr_t)-1) fn();
        }
    }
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

__attribute__((visibility("default")))
void* dlopen(const char* filename, int flags) {
    LdsoState* state = g_dlfcn_state;
    if (!state) return NULL;
    if (!filename) return &state->objects[0];

    int global = (flags & RTLD_GLOBAL) != 0;
    size_t prev_count = state->object_count;
    LdsoObject* loaded = NULL;
    if (ldso_load_library(state, filename, state->objects[0].runpath,
                          global, &loaded) < 0) {
        for (size_t i = prev_count; i < state->object_count; i++) {
            ldso_unmap_object(&state->objects[i]);
            ld_memset(&state->objects[i], 0, sizeof(LdsoObject));
        }
        state->object_count = prev_count;
        return NULL;
    }
    if (ldso_relocate_and_protect_from(state, prev_count) < 0) {
        for (size_t i = prev_count; i < state->object_count; i++) {
            ldso_unmap_object(&state->objects[i]);
            ld_memset(&state->objects[i], 0, sizeof(LdsoObject));
        }
        state->object_count = prev_count;
        return NULL;
    }
    ldso_run_init_arrays(state, prev_count);
    return loaded;
}

__attribute__((visibility("default")))
void* dlsym(void* handle, const char* symbol) {
    LdsoState* state = g_dlfcn_state;
    if (!state || !symbol) return NULL;
    uint64_t addr = 0;
    if (handle == RTLD_DEFAULT || handle == RTLD_NEXT) {
        if (ldso_resolve_symbol(state, &state->objects[0], symbol, 0,
                                &addr, NULL) == 0) {
            return (void*)(uintptr_t)addr;
        }
        ld_set_error(state, "symbol not found: ", symbol);
        return NULL;
    }
    const LdsoObject* obj = (const LdsoObject*)handle;
    if (obj < state->objects || obj >= state->objects + LDSO_MAX_OBJECTS
        || !obj->used) {
        ld_set_error(state, "invalid dlopen handle", "");
        return NULL;
    }
    if (ldso_lookup_in_object(obj, symbol, &addr, NULL) == 0) {
        return (void*)(uintptr_t)addr;
    }
    for (size_t i = 0; i < obj->needed_count; i++) {
        LdsoObject* dep = ldso_find_loaded(state, obj->needed[i]);
        if (dep && ldso_lookup_in_object(dep, symbol, &addr, NULL) == 0) {
            return (void*)(uintptr_t)addr;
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
        ldso_unmap_object(obj);
        ld_memset(obj, 0, sizeof(*obj));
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

__attribute__((visibility("default")))
void _dl_fini(void) {
    LdsoState* state = g_dlfcn_state;
    if (!state) return;
    for (size_t i = 0; i < state->object_count; i++) {
        ldso_run_fini_array(&state->objects[i]);
    }
}
