#include "ldso_internal.h"

#ifndef LDSO_HOST_TEST
#include "libneva.h"
#endif

LdsoObject* ldso_find_loaded(LdsoState* state, const char* name) {
    if (!state || !name || !*name) return NULL;
    if (ld_strchr(name, '/') != NULL) {
        char canon[LDSO_PATH_MAX];
        if (ldso_canonicalize_path(name, canon, sizeof(canon)) < 0) return NULL;
        for (size_t i = 0; i < state->object_count; i++) {
            LdsoObject* obj = &state->objects[i];
            if (!obj->used) continue;
            if (ld_strcmp(obj->path, canon) == 0) return obj;
        }
        return NULL;
    }

    // Bare name (e.g. DT_NEEDED SONAME): prefer explicit DT_SONAME matches,
    // then fall back to exact recorded soname (never colliding two pathed loads).
    for (size_t i = 0; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used) continue;
        if (obj->has_soname && ld_strcmp(obj->soname, name) == 0) return obj;
    }
    for (size_t i = 0; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used) continue;
        if (ld_strcmp(obj->soname, name) == 0) return obj;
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
            if (cur->dep_count > 0U) {
                for (size_t i = 0; i < cur->dep_count; i++) {
                    size_t dep_idx = cur->dep_indices[i];
                    if (dep_idx < state->object_count
                        && state->objects[dep_idx].used
                        && !state->closure_mask[dep_idx]) {
                        state->closure_mask[dep_idx] = 1U;
                        queue[tail++] = dep_idx;
                    }
                }
            } else {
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
    }
    state->closure_requester = requester;
    state->closure_generation = state->resolve_generation;
}

static inline uint32_t sym_cache_index(uint32_t gnu_hash, uint32_t ver_hash) {
    uint32_t mixed = gnu_hash ^ (ver_hash * 0x9E3779B1U);
    return (mixed ^ (mixed >> 11)) & (LDSO_SYM_CACHE_SETS - 1U);
}

static void sym_cache_store(LdsoState* state, uint32_t hash,
                            const char* name, uint32_t ver_hash,
                            const char* ver_name, uint64_t addr,
                            const LdsoElf64Sym* sym, const LdsoObject* def_obj) {
    LdsoSymCacheEntry* ways = state->sym_cache[sym_cache_index(hash, ver_hash)];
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
        .ver_hash = ver_hash,
        .name = name,
        .ver_name = ver_name,
        .addr = addr,
        .sym = sym,
        .def_obj = def_obj,
    };
}

int ldso_resolve_symbol_versioned(LdsoState* state, const LdsoObject* requester,
                                  const char* name, const LdsoSymVersion* ver,
                                  int skip_copy_main,
                                  uint64_t* addr_out,
                                  const LdsoElf64Sym** sym_out,
                                  const LdsoObject** def_obj_out) {
    if (!state || !name || !addr_out) return -1;
    if (state->resolve_generation == 0U) state->resolve_generation = 1U;

    uint32_t gnu_hash = ldso_gnu_hash(name);
    const char* ver_name = (ver && ver->name) ? ver->name : NULL;
    uint32_t ver_hash = ver_name
        ? (ver->hash ? ver->hash : ldso_gnu_hash(ver_name)) : 0U;
    int use_global_cache = (!skip_copy_main && (!requester || requester->global));
    if (use_global_cache) {
        LdsoSymCacheEntry* ways =
            state->sym_cache[sym_cache_index(gnu_hash, ver_hash)];
        for (uint32_t w = 0U; w < LDSO_SYM_CACHE_WAYS; w++) {
            const LdsoSymCacheEntry* cached = &ways[w];
            if (cached->generation == state->resolve_generation
                && cached->hash == gnu_hash
                && cached->ver_hash == ver_hash
                && cached->name
                && (cached->name == name || ld_strcmp(cached->name, name) == 0)
                && ((!cached->ver_name && !ver_name)
                    || (cached->ver_name && ver_name
                        && (cached->ver_name == ver_name
                            || ld_strcmp(cached->ver_name, ver_name) == 0)))) {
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

    int closure_ready = 0;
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
        if (!obj->global && obj != requester) {
            if (!requester) continue;
            if (!closure_ready) {
                ensure_requester_closure(state, requester);
                closure_ready = 1;
            }
            if (!state->closure_mask[i]) continue;
        }

        uint64_t addr = 0;
        const LdsoElf64Sym* sym = NULL;
        if (ldso_lookup_in_object_hashed_ver(obj, name, ver, gnu_hash,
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
                if (use_global_cache && !ver_name && obj->global && obj->strtab
                    && sym->st_name < obj->strsz) {
                    sym_cache_store(state, gnu_hash, obj->strtab + sym->st_name,
                                    ver_hash, NULL, addr, sym, obj);
                }
                return 0;
            }
        }
    }
    if (found_weak) {
        *addr_out = weak_addr;
        if (sym_out) *sym_out = weak_sym;
        if (def_obj_out) *def_obj_out = weak_obj;
        if (use_global_cache && !ver_name && weak_obj && weak_obj->global
            && weak_obj->strtab && weak_sym
            && weak_sym->st_name < weak_obj->strsz) {
            sym_cache_store(state, gnu_hash, weak_obj->strtab + weak_sym->st_name,
                            ver_hash, NULL, weak_addr, weak_sym, weak_obj);
        }
        return 0;
    }
    return -1;
}

int ldso_resolve_symbol(LdsoState* state, const LdsoObject* requester,
                        const char* name, int skip_copy_main,
                        uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                        const LdsoObject** def_obj_out) {
    return ldso_resolve_symbol_versioned(state, requester, name, NULL,
                                         skip_copy_main, addr_out, sym_out,
                                         def_obj_out);
}

void ldso_promote_global(LdsoState* state, LdsoObject* root) {
    if (!state || !root || !root->used) return;
    size_t root_idx = (size_t)(root - state->objects);
    if (root_idx >= state->object_count) return;
    uint8_t visited[LDSO_MAX_OBJECTS];
    size_t queue[LDSO_MAX_OBJECTS];
    ld_memset(visited, 0, sizeof(visited));
    size_t head = 0;
    size_t tail = 0;
    visited[root_idx] = 1U;
    queue[tail++] = root_idx;
    int changed = 0;
    while (head < tail) {
        LdsoObject* cur = &state->objects[queue[head++]];
        if (!cur->used) continue;
        if (!cur->global) {
            cur->global = 1;
            changed = 1;
        }
        if (cur->dep_count > 0U) {
            for (size_t i = 0; i < cur->dep_count; i++) {
                size_t dep_idx = cur->dep_indices[i];
                if (dep_idx < state->object_count
                    && state->objects[dep_idx].used
                    && !visited[dep_idx]) {
                    visited[dep_idx] = 1U;
                    queue[tail++] = dep_idx;
                }
            }
        } else {
            for (size_t i = 0; i < cur->needed_count; i++) {
                LdsoObject* dep = ldso_find_loaded(state, cur->needed[i]);
                if (!dep) continue;
                size_t dep_idx = (size_t)(dep - state->objects);
                if (dep_idx < state->object_count && !visited[dep_idx]) {
                    visited[dep_idx] = 1U;
                    queue[tail++] = dep_idx;
                }
            }
        }
    }
    if (changed) ldso_invalidate_resolve_cache(state);
}

int ldso_foreach_preload_entry(LdsoState* state, const char* preload_list,
                               LdsoPreloadLoaderFn loader, void* ctx) {
    if (!state || state->secure || !preload_list || !*preload_list || !loader) {
        return 0;
    }
    const char* p = preload_list;
    int loaded = 0;
    while (*p) {
        while (*p == ':' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != ':' && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);
        if (len == 0U || len >= LDSO_PATH_MAX) continue;
        char entry[LDSO_PATH_MAX];
        ld_memcpy(entry, start, len);
        entry[len] = '\0';
        if (loader(state, entry, ctx) == 0) {
            loaded++;
        }
    }
    return loaded;
}

#ifndef LDSO_HOST_TEST

static int try_open_in_dirs(LdsoState* state, const char* dirs,
                            const char* origin_path, int is_rpath,
                            const char* name, char* resolved_path,
                            size_t cap, uint32_t* vmo_out) {
    if (!dirs || !*dirs) return -1;
    const char* cur = dirs;
    size_t name_len = ld_strlen(name);
    for (;;) {
        const char* colon = ld_strchr(cur, ':');
        size_t dir_len = colon ? (size_t)(colon - cur) : ld_strlen(cur);
        if (dir_len > 0U) {
            char expanded[LDSO_PATH_MAX];
            int dir_ok = 0;
            if (is_rpath) {
                dir_ok = (ldso_expand_rpath_entry(
                              cur, dir_len, origin_path, state->secure,
                              expanded, sizeof(expanded)) == 0);
            } else if (dir_len < sizeof(expanded)
                       && (!state->secure || cur[0] == '/')) {
                ld_memcpy(expanded, cur, dir_len);
                expanded[dir_len] = '\0';
                dir_ok = 1;
            }

            if (dir_ok) {
                size_t exp_len = ld_strlen(expanded);
                char combined[LDSO_PATH_MAX];
                if (exp_len > 0U && exp_len + 1U + name_len < sizeof(combined)) {
                    ld_memcpy(combined, expanded, exp_len);
                    size_t pos = exp_len;
                    if (combined[pos - 1U] != '/') combined[pos++] = '/';
                    ld_memcpy(combined + pos, name, name_len);
                    combined[pos + name_len] = '\0';
                    if (ldso_canonicalize_path(combined, resolved_path, cap) == 0
                        && ldso_open_vmo(state, resolved_path, vmo_out) == 0) {
                        return 0;
                    }
                }
            }
        }
        if (!colon) break;
        cur = colon + 1;
    }
    return -1;
}

static int open_library_vmo(LdsoState* state, const char* name,
                            const LdsoObject* requester, char* resolved_path,
                            size_t cap, uint32_t* vmo_out) {
    if (ld_strchr(name, '/') != NULL) {
        if (ldso_canonicalize_path(name, resolved_path, cap) < 0) return -1;
        return ldso_open_vmo(state, resolved_path, vmo_out);
    }

    // ELF gABI search order:
    // 1. DT_RPATH (only when DT_RUNPATH is absent on the requester).
    if (requester && !requester->runpath) {
        if (requester->rpath
            && try_open_in_dirs(state, requester->rpath, requester->path, 1,
                                name, resolved_path, cap, vmo_out) == 0) {
            return 0;
        }
        const LdsoObject* main_obj = &state->objects[0];
        if (requester != main_obj && main_obj->used && !main_obj->runpath
            && main_obj->rpath
            && try_open_in_dirs(state, main_obj->rpath, main_obj->path, 1,
                                name, resolved_path, cap, vmo_out) == 0) {
            return 0;
        }
    }

    // 2. LD_LIBRARY_PATH (ignored when AT_SECURE != 0).
    if (!state->secure && state->ld_library_path[0] != '\0'
        && try_open_in_dirs(state, state->ld_library_path, NULL, 0,
                            name, resolved_path, cap, vmo_out) == 0) {
        return 0;
    }

    // 3. DT_RUNPATH of the immediate requesting object.
    if (requester && requester->runpath
        && try_open_in_dirs(state, requester->runpath, requester->path, 1,
                            name, resolved_path, cap, vmo_out) == 0) {
        return 0;
    }

    // 4. Default system search directories.
    return try_open_in_dirs(state, "/lib:/usr/lib", NULL, 0,
                            name, resolved_path, cap, vmo_out);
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

int ldso_load_object_deps(LdsoState* state, size_t root_slot, int global) {
    if (!state || root_slot >= state->object_count
        || !state->objects[root_slot].used) {
        return -1;
    }
    // BFS over queued objects so DT_NEEDED dependencies are loaded in
    // breadth-first symbol resolution order without recursion.
    size_t bfs_queue[LDSO_MAX_OBJECTS];
    size_t q_head = 0;
    size_t q_tail = 0;
    bfs_queue[q_tail++] = root_slot;

    while (q_head < q_tail) {
        size_t cur_slot = bfs_queue[q_head++];
        LdsoObject* cur = &state->objects[cur_slot];
        for (size_t i = 0; i < cur->needed_count; i++) {
            const char* dep_name = cur->needed[i];
            LdsoObject* dep = ldso_find_loaded(state, dep_name);
            if (dep) {
                dep->ref_count++;
                if (cur->dep_count < LDSO_MAX_NEEDED) {
                    cur->dep_indices[cur->dep_count++] =
                        (uint16_t)(dep - state->objects);
                }
                if (global) ldso_promote_global(state, dep);
                continue;
            }
            char dep_path[LDSO_PATH_MAX];
            uint32_t dep_vmo = NEVA_INVALID_HANDLE;
            if (open_library_vmo(state, dep_name, cur, dep_path,
                                 sizeof(dep_path), &dep_vmo) < 0) {
                ld_set_error(state, "cannot open dependency: ", dep_name);
                return -1;
            }
            dep = ldso_find_loaded(state, dep_path);
            if (dep) {
                (void)sys_handle_close(dep_vmo);
                dep->ref_count++;
                if (cur->dep_count < LDSO_MAX_NEEDED) {
                    cur->dep_indices[cur->dep_count++] =
                        (uint16_t)(dep - state->objects);
                }
                if (global) ldso_promote_global(state, dep);
                continue;
            }
            size_t dep_slot = 0;
            if (alloc_object_slot(state, &dep_slot) < 0) {
                (void)sys_handle_close(dep_vmo);
                ld_set_error(state, "object table full", "");
                return -1;
            }
            if (ldso_map_vmo(state, dep_vmo, dep_path, 0,
                             &state->objects[dep_slot]) < 0) {
                (void)sys_handle_close(dep_vmo);
                ld_memset(&state->objects[dep_slot], 0, sizeof(LdsoObject));
                ld_set_error(state, "invalid dependency: ", dep_path);
                return -1;
            }
            (void)sys_handle_close(dep_vmo);
            state->objects[dep_slot].ref_count = 1;
            state->objects[dep_slot].global = global ? 1 : 0;
            state->objects[dep_slot].dep_count = 0;
            state->objects[dep_slot].obj_gen = ++state->obj_gen_seq;
            state->dlpi_adds++;
            if (cur->dep_count < LDSO_MAX_NEEDED) {
                cur->dep_indices[cur->dep_count++] = (uint16_t)dep_slot;
            }
            ldso_invalidate_resolve_cache(state);
            bfs_queue[q_tail++] = dep_slot;
        }
    }
    return 0;
}

typedef struct {
    size_t* slots;
    size_t max_slots;
    size_t count;
} LdsoPreloadCtx;

static int map_one_preload(LdsoState* state, const char* name, void* raw_ctx) {
    LdsoPreloadCtx* ctx = (LdsoPreloadCtx*)raw_ctx;
    LdsoObject* existing = ldso_find_loaded(state, name);
    if (existing) {
        existing->ref_count++;
        existing->nodelete = 1;
        ldso_promote_global(state, existing);
        return 0;
    }

    char resolved_path[LDSO_PATH_MAX];
    uint32_t vmo = NEVA_INVALID_HANDLE;
    if (open_library_vmo(state, name, &state->objects[0], resolved_path,
                         sizeof(resolved_path), &vmo) < 0) {
        ld_console_write(state->console, "ld-silt.so.1: LD_PRELOAD ignored: ");
        ld_console_write(state->console, name);
        ld_console_write(state->console, "\n");
        return -1;
    }

    existing = ldso_find_loaded(state, resolved_path);
    if (existing) {
        (void)sys_handle_close(vmo);
        existing->ref_count++;
        existing->nodelete = 1;
        ldso_promote_global(state, existing);
        return 0;
    }

    size_t slot = 0;
    if (alloc_object_slot(state, &slot) < 0) {
        (void)sys_handle_close(vmo);
        return -1;
    }
    if (ldso_map_vmo(state, vmo, resolved_path, 0, &state->objects[slot]) < 0) {
        (void)sys_handle_close(vmo);
        ld_memset(&state->objects[slot], 0, sizeof(LdsoObject));
        ld_console_write(state->console, "ld-silt.so.1: invalid LD_PRELOAD: ");
        ld_console_write(state->console, resolved_path);
        ld_console_write(state->console, "\n");
        return -1;
    }
    (void)sys_handle_close(vmo);
    state->objects[slot].ref_count = 1;
    state->objects[slot].global = 1;
    state->objects[slot].nodelete = 1;
    state->objects[slot].dep_count = 0;
    state->objects[slot].obj_gen = ++state->obj_gen_seq;
    state->dlpi_adds++;
    ldso_invalidate_resolve_cache(state);
    if (ctx && ctx->slots && ctx->count < ctx->max_slots) {
        ctx->slots[ctx->count++] = slot;
    }
    return 0;
}

int ldso_load_preloads(LdsoState* state, const char* preload_list,
                       size_t* slots_out, size_t max_slots, size_t* count_out) {
    if (count_out) *count_out = 0U;
    if (!state || state->secure || !preload_list || !*preload_list) return 0;
    LdsoPreloadCtx ctx = {
        .slots = slots_out,
        .max_slots = max_slots,
        .count = 0U,
    };
    (void)ldso_foreach_preload_entry(state, preload_list, map_one_preload, &ctx);
    if (count_out) *count_out = ctx.count;
    return 0;
}

int ldso_load_library(LdsoState* state, const char* name,
                      const LdsoObject* requester, int global,
                      LdsoObject** out) {
    if (!state || !name || !*name) return -1;
    LdsoObject* existing = ldso_find_loaded(state, name);
    if (existing) {
        existing->ref_count++;
        if (global) ldso_promote_global(state, existing);
        if (out) *out = existing;
        return 0;
    }

    char resolved_path[LDSO_PATH_MAX];
    uint32_t vmo = NEVA_INVALID_HANDLE;
    if (open_library_vmo(state, name, requester, resolved_path,
                         sizeof(resolved_path), &vmo) < 0) {
        ld_set_error(state, "cannot open shared object: ", name);
        return -1;
    }

    // Re-check by canonicalized path after resolution so the same file is not
    // mapped twice under different lookup names.
    existing = ldso_find_loaded(state, resolved_path);
    if (existing) {
        (void)sys_handle_close(vmo);
        existing->ref_count++;
        if (global) ldso_promote_global(state, existing);
        if (out) *out = existing;
        return 0;
    }

    size_t root_slot = 0;
    if (alloc_object_slot(state, &root_slot) < 0) {
        (void)sys_handle_close(vmo);
        ld_set_error(state, "object table full", "");
        return -1;
    }
    if (ldso_map_vmo(state, vmo, resolved_path, 0,
                     &state->objects[root_slot]) < 0) {
        (void)sys_handle_close(vmo);
        ld_memset(&state->objects[root_slot], 0, sizeof(LdsoObject));
        ld_set_error(state, "invalid shared object: ", resolved_path);
        return -1;
    }
    (void)sys_handle_close(vmo);
    state->objects[root_slot].ref_count = 1;
    state->objects[root_slot].global = global ? 1 : 0;
    state->objects[root_slot].dep_count = 0;
    state->objects[root_slot].obj_gen = ++state->obj_gen_seq;
    state->dlpi_adds++;
    ldso_invalidate_resolve_cache(state);

    if (ldso_load_object_deps(state, root_slot, global) < 0) {
        return -1;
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
        if (ldso_relocate_object(state, obj,
                                 ldso_resolve_symbol_versioned) < 0) {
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
#endif
