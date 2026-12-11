#include "ldso_internal.h"

#include "libneva.h"

LdsoObject* ldso_find_loaded(LdsoState* state, const char* name) {
    if (!state || !name) return NULL;
    const char* base = ld_basename(name);
    for (size_t i = 0; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used) continue;
        if (ld_strcmp(obj->path, name) == 0
            || ld_strcmp(obj->soname, name) == 0
            || ld_strcmp(obj->soname, base) == 0) {
            return obj;
        }
    }
    return NULL;
}

void ldso_invalidate_resolve_cache(LdsoState* state) {
    if (!state) return;
    state->resolve_generation++;
    if (state->resolve_generation == 0U) {
        ld_memset(state->sym_cache, 0, sizeof(state->sym_cache));
        state->resolve_generation = 1U;
    }
    state->closure_requester = NULL;
    state->closure_generation = 0U;
}

static void ensure_requester_closure(LdsoState* state,
                                     const LdsoObject* requester) {
    if (!state || !requester) return;
    if (state->resolve_generation == 0U) state->resolve_generation = 1U;
    if (state->closure_requester == requester
        && state->closure_generation == state->resolve_generation) {
        return;
    }

    ld_memset(state->closure_mask, 0, sizeof(state->closure_mask));
    size_t req_idx = (size_t)(requester - state->objects);
    if (req_idx < state->object_count) {
        size_t queue[LDSO_MAX_OBJECTS];
        size_t head = 0;
        size_t tail = 0;
        state->closure_mask[req_idx] = 1U;
        queue[tail++] = req_idx;

        while (head < tail) {
            const LdsoObject* cur = &state->objects[queue[head++]];
            for (size_t i = 0; i < cur->needed_count; i++) {
                LdsoObject* dep = ldso_find_loaded(state, cur->needed[i]);
                if (!dep) continue;
                size_t dep_idx = (size_t)(dep - state->objects);
                if (dep_idx < state->object_count
                    && !state->closure_mask[dep_idx]) {
                    state->closure_mask[dep_idx] = 1U;
                    queue[tail++] = dep_idx;
                }
            }
        }
    }
    state->closure_requester = requester;
    state->closure_generation = state->resolve_generation;
}

static void sym_cache_store(LdsoState* state, uint32_t hash,
                            const char* name, uint64_t addr,
                            const LdsoElf64Sym* sym, const LdsoObject* def_obj) {
    LdsoSymCacheEntry* ways = state->sym_cache[hash & (LDSO_SYM_CACHE_SETS - 1U)];
    uint32_t slot = 0U;
    if (ways[0].generation == state->resolve_generation) {
        if (ways[1].generation != state->resolve_generation) {
            slot = 1U;
        } else {
            ways[1] = ways[0];
            slot = 0U;
        }
    }
    ways[slot] = (LdsoSymCacheEntry){
        .generation = state->resolve_generation,
        .hash = hash,
        .name = name,
        .addr = addr,
        .sym = sym,
        .def_obj = def_obj,
    };
}

int ldso_resolve_symbol(LdsoState* state, const LdsoObject* requester,
                        const char* name, int skip_copy_main,
                        uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                        const LdsoObject** def_obj_out) {
    if (!state || !name || !addr_out) return -1;
    if (state->resolve_generation == 0U) state->resolve_generation = 1U;

    uint32_t gnu_hash = ldso_gnu_hash(name);
    int use_global_cache = (!skip_copy_main && (!requester || requester->global));
    if (use_global_cache) {
        LdsoSymCacheEntry* ways =
            state->sym_cache[gnu_hash & (LDSO_SYM_CACHE_SETS - 1U)];
        for (uint32_t w = 0U; w < LDSO_SYM_CACHE_WAYS; w++) {
            const LdsoSymCacheEntry* cached = &ways[w];
            if (cached->generation == state->resolve_generation
                && cached->hash == gnu_hash
                && cached->name
                && (cached->name == name || ld_strcmp(cached->name, name) == 0)) {
                *addr_out = cached->addr;
                if (sym_out) *sym_out = cached->sym;
                if (def_obj_out) *def_obj_out = cached->def_obj;
                if (w == 1U) {
                    LdsoSymCacheEntry tmp = ways[1];
                    ways[1] = ways[0];
                    ways[0] = tmp;
                }
                return 0;
            }
        }
    }

    if (requester) ensure_requester_closure(state, requester);

    int sysv_ready = 0;
    uint32_t sysv_hash = 0;
    int found_weak = 0;
    uint64_t weak_addr = 0;
    const LdsoElf64Sym* weak_sym = NULL;
    const LdsoObject* weak_obj = NULL;

    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (!obj->used) continue;
        if (skip_copy_main && obj->is_main) continue;
        if (!obj->global && obj != requester
            && (!requester || !state->closure_mask[i])) {
            continue;
        }

        uint64_t addr = 0;
        const LdsoElf64Sym* sym = NULL;
        if (ldso_lookup_in_object_hashed(obj, name, gnu_hash,
                                         &sysv_ready, &sysv_hash,
                                         &addr, &sym) == 0) {
            if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
                if (!found_weak) {
                    found_weak = 1;
                    weak_addr = addr;
                    weak_sym = sym;
                    weak_obj = obj;
                }
            } else {
                *addr_out = addr;
                if (sym_out) *sym_out = sym;
                if (def_obj_out) *def_obj_out = obj;
                if (use_global_cache && obj->global && obj->strtab) {
                    sym_cache_store(state, gnu_hash, obj->strtab + sym->st_name,
                                    addr, sym, obj);
                }
                return 0;
            }
        }
    }
    if (found_weak) {
        *addr_out = weak_addr;
        if (sym_out) *sym_out = weak_sym;
        if (def_obj_out) *def_obj_out = weak_obj;
        if (use_global_cache && weak_obj && weak_obj->global
            && weak_obj->strtab && weak_sym) {
            sym_cache_store(state, gnu_hash, weak_obj->strtab + weak_sym->st_name,
                            weak_addr, weak_sym, weak_obj);
        }
        return 0;
    }
    return -1;
}

static int try_open_in_dirs(LdsoState* state, const char* dirs,
                            const char* name, char* resolved_path,
                            size_t cap, uint32_t* vmo_out) {
    if (!dirs || !*dirs) return -1;
    const char* cur = dirs;
    size_t name_len = ld_strlen(name);
    for (;;) {
        const char* colon = ld_strchr(cur, ':');
        size_t dir_len = colon ? (size_t)(colon - cur) : ld_strlen(cur);
        if (dir_len > 0 && dir_len + 1U + name_len < cap) {
            ld_memcpy(resolved_path, cur, dir_len);
            size_t pos = dir_len;
            if (resolved_path[pos - 1U] != '/') resolved_path[pos++] = '/';
            ld_memcpy(resolved_path + pos, name, name_len);
            resolved_path[pos + name_len] = '\0';
            if (ldso_open_vmo(state, resolved_path, vmo_out) == 0) return 0;
        }
        if (!colon) break;
        cur = colon + 1;
    }
    return -1;
}

static int open_library_vmo(LdsoState* state, const char* name,
                            const char* runpath, char* resolved_path,
                            size_t cap, uint32_t* vmo_out) {
    if (ld_strchr(name, '/')) {
        ld_strlcpy(resolved_path, name, cap);
        return ldso_open_vmo(state, resolved_path, vmo_out);
    }
    if (try_open_in_dirs(state, runpath, name, resolved_path, cap, vmo_out) == 0) {
        return 0;
    }
    if (try_open_in_dirs(state, state->ld_library_path, name,
                         resolved_path, cap, vmo_out) == 0) {
        return 0;
    }
    return try_open_in_dirs(state, "/lib", name, resolved_path, cap, vmo_out);
}

static int alloc_object_slot(LdsoState* state, size_t* index_out) {
    for (size_t i = 0; i < state->object_count; i++) {
        if (!state->objects[i].used) {
            *index_out = i;
            return 0;
        }
    }
    if (state->object_count >= LDSO_MAX_OBJECTS) return -1;
    *index_out = state->object_count++;
    return 0;
}

int ldso_load_library(LdsoState* state, const char* name,
                      const char* runpath, int global, LdsoObject** out) {
    if (!state || !name || !*name) return -1;
    LdsoObject* existing = ldso_find_loaded(state, name);
    if (existing) {
        existing->ref_count++;
        if (global && !existing->global) {
            existing->global = 1;
            ldso_invalidate_resolve_cache(state);
        }
        if (out) *out = existing;
        return 0;
    }

    char resolved_path[LDSO_PATH_MAX];
    uint32_t vmo = NEVA_INVALID_HANDLE;
    if (open_library_vmo(state, name, runpath, resolved_path,
                         sizeof(resolved_path), &vmo) < 0) {
        ld_set_error(state, "cannot open shared object: ", name);
        return -1;
    }

    size_t root_slot = 0;
    if (alloc_object_slot(state, &root_slot) < 0) {
        (void)sys_handle_close(vmo);
        ld_set_error(state, "object table full", "");
        return -1;
    }
    if (ldso_map_vmo(state, vmo, resolved_path,
                     &state->objects[root_slot]) < 0) {
        (void)sys_handle_close(vmo);
        ld_memset(&state->objects[root_slot], 0, sizeof(LdsoObject));
        ld_set_error(state, "invalid shared object: ", resolved_path);
        return -1;
    }
    (void)sys_handle_close(vmo);
    state->objects[root_slot].ref_count = 1;
    state->objects[root_slot].global = global ? 1 : 0;
    ldso_invalidate_resolve_cache(state);

    // BFS over newly queued objects so DT_NEEDED dependencies are loaded in
    // breadth-first symbol resolution order without recursion.
    size_t bfs_queue[LDSO_MAX_OBJECTS];
    size_t q_head = 0;
    size_t q_tail = 0;
    bfs_queue[q_tail++] = root_slot;

    while (q_head < q_tail) {
        LdsoObject* cur = &state->objects[bfs_queue[q_head++]];
        for (size_t i = 0; i < cur->needed_count; i++) {
            const char* dep_name = cur->needed[i];
            LdsoObject* dep = ldso_find_loaded(state, dep_name);
            if (dep) {
                dep->ref_count++;
                if (global && !dep->global) {
                    dep->global = 1;
                    ldso_invalidate_resolve_cache(state);
                }
                continue;
            }
            char dep_path[LDSO_PATH_MAX];
            uint32_t dep_vmo = NEVA_INVALID_HANDLE;
            if (open_library_vmo(state, dep_name, cur->runpath, dep_path,
                                 sizeof(dep_path), &dep_vmo) < 0) {
                ld_set_error(state, "cannot open dependency: ", dep_name);
                return -1;
            }
            size_t dep_slot = 0;
            if (alloc_object_slot(state, &dep_slot) < 0) {
                (void)sys_handle_close(dep_vmo);
                ld_set_error(state, "object table full", "");
                return -1;
            }
            if (ldso_map_vmo(state, dep_vmo, dep_path,
                             &state->objects[dep_slot]) < 0) {
                (void)sys_handle_close(dep_vmo);
                ld_memset(&state->objects[dep_slot], 0, sizeof(LdsoObject));
                ld_set_error(state, "invalid dependency: ", dep_path);
                return -1;
            }
            (void)sys_handle_close(dep_vmo);
            state->objects[dep_slot].ref_count = 1;
            state->objects[dep_slot].global = global ? 1 : 0;
            ldso_invalidate_resolve_cache(state);
            bfs_queue[q_tail++] = dep_slot;
        }
    }

    if (out) *out = &state->objects[root_slot];
    return 0;
}

int ldso_relocate_and_protect_from(LdsoState* state, size_t first_index) {
    if (!state) return -1;
    for (size_t i = first_index; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->has_tls || obj->tls_modid != 0) continue;
        if (ldso_tls_assign_object(state, obj) < 0) {
            return -1;
        }
    }
    // Relocate dependencies before main (Slot 0) so R_AARCH64_COPY in main
    // reads already-relocated data from shared libraries (e.g. environ).
    for (size_t i = state->object_count; i-- > first_index;) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used || obj->relocated) continue;
        if (ldso_relocate_object(state, obj, ldso_resolve_symbol) < 0) {
            return -1;
        }
    }
    for (size_t i = first_index; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used || obj->is_ldso || obj->relro_protected) continue;
        if (ldso_protect_relro(obj) < 0) {
            ld_set_error(state, "RELRO protect failed: ", obj->soname);
            return -1;
        }
        obj->relro_protected = 1;
    }
    return 0;
}
