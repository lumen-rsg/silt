#include "ldso_internal.h"

#include "libneva.h"
#include "process_image.h"

static LdsoState g_ldso;
static SiltExecInfoV3 g_scrubbed_exec_info;

__attribute__((used, visibility("hidden")))
uintptr_t __stack_chk_guard = 0x595E9FBD94FDA766ULL;

__attribute__((used, noreturn, visibility("hidden")))
void __stack_chk_fail(void) {
    ld_die(g_ldso.console ? g_ldso.console : 1U, "stack smashing detected");
}

static LDSO_NO_STACK_PROTECTOR __attribute__((noinline))
void ldso_init_stack_guard(uintptr_t ldso_base, uintptr_t exec_info_addr) {
    uintptr_t guard = 0;
    int got_entropy = 0;
    NevaStartupHandleV1 sys_rec;
    if (neva_startup_find("system", &sys_rec) == NEVA_STATUS_OK) {
        int64_t filled = (int64_t)sys_rpc(
            sys_rec.handle, SYSTEM_RPC_ENTROPY,
            (uint64_t)(uintptr_t)&guard, (uint64_t)sizeof(guard));
        if (filled == (int64_t)sizeof(guard)) {
            got_entropy = 1;
        }
    }
    if (!got_entropy) {
        uint64_t z = (uint64_t)ldso_base ^ ((uint64_t)exec_info_addr << 13)
            ^ (uint64_t)(uintptr_t)&guard
            ^ ((uint64_t)sys_getpid() * 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        guard = (uintptr_t)(z ^ (z >> 31));
    }
    if (guard == 0U) {
        guard = 0x595E9FBD94FDA766ULL;
    }
    __atomic_store_n(&__stack_chk_guard, guard, __ATOMIC_RELEASE);
}

static void extract_env_value(const SiltExecInfoV3* info, const char* prefix,
                              size_t prefix_len, char* out, size_t cap) {
    if (!out || cap == 0U) return;
    out[0] = '\0';
    if (!info || !prefix || prefix_len == 0U) return;
    uint16_t count = info->environment_count;
    if (count > SILT_EXEC_ENVIRONMENT_MAX) count = SILT_EXEC_ENVIRONMENT_MAX;
    for (uint16_t i = 0; i < count; i++) {
        const SiltExecStringV2* s = &info->environment[i];
        if ((size_t)s->offset >= info->string_bytes
            || (size_t)s->length >= (size_t)info->string_bytes - (size_t)s->offset) {
            continue;
        }
        const char* entry = info->strings + s->offset;
        if (s->length > prefix_len && ld_strncmp(entry, prefix, prefix_len) == 0) {
            ld_strlcpy(out, entry + prefix_len, cap);
            return;
        }
    }
}

static void extract_working_dir(const SiltExecInfoV3* info, char* out,
                                size_t cap) {
    if (!out || cap == 0U) return;
    out[0] = '\0';
    if (!info) return;
    const SiltExecStringV2* wd = &info->working_directory;
    if (wd->length == 0U || (size_t)wd->offset >= info->string_bytes
        || (size_t)wd->length >= (size_t)info->string_bytes - (size_t)wd->offset) {
        return;
    }
    ld_strlcpy(out, info->strings + wd->offset, cap);
}

static int vfs_path_exists_cb(const char* path, void* ctx) {
    return ldso_path_exists((LdsoState*)ctx, path);
}

static void ldso_fill_aux_random(LdsoState* state, uintptr_t ldso_base) {
    if (!state) return;
    NevaStartupHandleV1 sys_rec;
    if (neva_startup_find("system", &sys_rec) == NEVA_STATUS_OK) {
        int64_t filled = (int64_t)sys_rpc(
            sys_rec.handle, SYSTEM_RPC_ENTROPY,
            (uint64_t)(uintptr_t)state->aux_random_bytes,
            (uint64_t)sizeof(state->aux_random_bytes));
        if (filled == (int64_t)sizeof(state->aux_random_bytes)) {
            state->aux_random = (uintptr_t)state->aux_random_bytes;
            return;
        }
    }
    uint64_t seed = (uint64_t)__stack_chk_guard ^ (uint64_t)ldso_base
        ^ ((uint64_t)sys_getpid() * 0x9E3779B97F4A7C15ULL);
    for (size_t i = 0; i < 2U; i++) {
        seed += 0x9E3779B97F4A7C15ULL;
        uint64_t z = (seed ^ (seed >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= (z >> 31);
        ld_memcpy(state->aux_random_bytes + i * 8U, &z, 8U);
    }
    state->aux_random = (uintptr_t)state->aux_random_bytes;
}

static const SiltExecInfoV3* scrub_secure_exec_info(const SiltExecInfoV3* info,
                                                    int secure,
                                                    uintptr_t* exec_info_slot) {
    if (!info || !secure) return info;
    if (info->environment_count == 0U
        || info->environment_count > SILT_EXEC_ENVIRONMENT_MAX
        || info->string_bytes > SILT_EXEC_STRING_BYTES) {
        return info;
    }
    int needs_scrub = 0;
    for (uint16_t i = 0; i < info->environment_count; i++) {
        const SiltExecStringV2* s = &info->environment[i];
        if ((size_t)s->offset >= info->string_bytes
            || (size_t)s->length >= (size_t)info->string_bytes - (size_t)s->offset) {
            continue;
        }
        if (ldso_is_secure_scrubbed_env(info->strings + s->offset, s->length)) {
            needs_scrub = 1;
            break;
        }
    }
    if (!needs_scrub) return info;

    ld_memcpy(&g_scrubbed_exec_info, info, sizeof(g_scrubbed_exec_info));
    uint16_t kept = 0;
    for (uint16_t i = 0; i < g_scrubbed_exec_info.environment_count; i++) {
        SiltExecStringV2 s = g_scrubbed_exec_info.environment[i];
        if ((size_t)s.offset < g_scrubbed_exec_info.string_bytes
            && (size_t)s.length < (size_t)g_scrubbed_exec_info.string_bytes - (size_t)s.offset
            && ldso_is_secure_scrubbed_env(g_scrubbed_exec_info.strings + s.offset,
                                           s.length)) {
            ld_memset(g_scrubbed_exec_info.strings + s.offset, 0, s.length);
            continue;
        }
        g_scrubbed_exec_info.environment[kept++] = s;
    }
    for (uint16_t i = kept; i < g_scrubbed_exec_info.environment_count; i++) {
        g_scrubbed_exec_info.environment[i] = (SiltExecStringV2){ 0, 0 };
    }
    g_scrubbed_exec_info.environment_count = kept;
    if (exec_info_slot) {
        *exec_info_slot = (uintptr_t)&g_scrubbed_exec_info;
    }
    return &g_scrubbed_exec_info;
}

static int populate_self_segments(LdsoObject* self, uintptr_t ldso_base,
                                  const LdsoElf64Phdr* phdrs, uint16_t phnum) {
    uintptr_t min_start = UINTPTR_MAX;
    uintptr_t max_end = 0;
    for (uint16_t i = 0; i < phnum; i++) {
        const LdsoElf64Phdr* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        if (self->segment_count >= LDSO_MAX_SEGMENTS) return -1;

        uint64_t va_end = 0;
        uint64_t va_page_end = 0;
        if (__builtin_add_overflow(ph->p_vaddr, ph->p_memsz, &va_end)
            || __builtin_add_overflow(va_end, (uint64_t)(LDSO_PAGE_SIZE - 1U),
                                      &va_page_end)) {
            return -1;
        }
        va_page_end &= ~(uint64_t)(LDSO_PAGE_SIZE - 1U);
        uint64_t va_page_start = ph->p_vaddr & ~(uint64_t)(LDSO_PAGE_SIZE - 1U);

        uintptr_t seg_start = 0;
        uintptr_t seg_end = 0;
        if (__builtin_add_overflow(ldso_base, (uintptr_t)va_page_start,
                                   &seg_start)
            || __builtin_add_overflow(ldso_base, (uintptr_t)va_page_end,
                                      &seg_end)
            || seg_end <= seg_start) {
            return -1;
        }
        uint32_t prot = 0;
        if (ph->p_flags & PF_R) prot |= LDSO_SEG_PROT_R;
        if (ph->p_flags & PF_W) prot |= LDSO_SEG_PROT_W;
        if (ph->p_flags & PF_X) prot |= LDSO_SEG_PROT_X;

        self->segments[self->segment_count++] = (LdsoSegment){
            .start = seg_start,
            .len = seg_end - seg_start,
            .prot = prot,
        };
        if (seg_start < min_start) min_start = seg_start;
        if (seg_end > max_end) max_end = seg_end;
    }
    if (self->segment_count == 0U || min_start >= max_end) return -1;
    self->map_base = min_start;
    self->map_end = max_end;
    return 0;
}

static uintptr_t ldso_alloc_main_stack(void) {
    size_t total = LDSO_MAIN_STACK_GUARD + LDSO_MAIN_STACK_SIZE;
    int64_t base = sys_mmap_raw(
        NULL, total, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        NEVA_INVALID_HANDLE, 0);
    if (base < (int64_t)USER_MMAP_BASE) return 0;
    (void)sys_mprotect((void*)(uintptr_t)base, LDSO_MAIN_STACK_GUARD, VM_PROT_NONE);
    return ((uintptr_t)base + total) & ~(uintptr_t)15U;
}

static __attribute__((noinline))
LdsoStartTarget _dl_start_main(int argc, char** argv, uintptr_t exec_info_addr,
                               uintptr_t ldso_base, uintptr_t* exec_info_slot) {
    // g_ldso resides in demand-zero .bss; skip eager zeroing (~651 KiB / 163 faults).
    NevaStartupHandleV1 rec;
    if (neva_startup_find("console", &rec) == NEVA_STATUS_OK) {
        g_ldso.console = rec.handle;
    } else {
        g_ldso.console = 1U;
    }
    if (neva_startup_find("fs.root", &rec) == NEVA_STATUS_OK) {
        g_ldso.fs_root = rec.handle;
    }

    const SiltExecInfoV3* info = (const SiltExecInfoV3*)exec_info_addr;
    if (!silt_exec_info_v3_valid(info)
        || (info->dyn_flags & SILT_EXEC_DYN_FLAG_PRESENT) == 0
        || !info->dyn_exec_vmo) {
        ld_die(g_ldso.console, "missing dynamic executable handoff");
    }

    // SR-SEC-08: Detect elevated/secure execution from real vs effective IDs
    // (and any exec handoff secure flag) before inspecting environment paths,
    // and scrub LD_* variables from the handoff passed to the executable.
    uintptr_t uid = (uintptr_t)neva_getuid();
    uintptr_t euid = (uintptr_t)neva_geteuid();
    uintptr_t gid = (uintptr_t)neva_getgid();
    uintptr_t egid = (uintptr_t)neva_getegid();
    if (uid != euid || gid != egid) {
        g_ldso.secure = 1;
    }
#ifdef SILT_EXEC_DYN_FLAG_SECURE
    if ((info->dyn_flags & SILT_EXEC_DYN_FLAG_SECURE) != 0U) {
        g_ldso.secure = 1;
    }
#endif
    info = scrub_secure_exec_info(info, g_ldso.secure, exec_info_slot);
    if (!g_ldso.secure) {
        extract_env_value(info, "LD_LIBRARY_PATH=", 16U,
                          g_ldso.ld_library_path, sizeof(g_ldso.ld_library_path));
        extract_env_value(info, "LD_PRELOAD=", 11U,
                          g_ldso.ld_preload, sizeof(g_ldso.ld_preload));
    }

    char path_env[LDSO_ENV_MAX];
    char cwd[LDSO_PATH_MAX];
    extract_env_value(info, "PATH=", 5U, path_env, sizeof(path_env));
    extract_working_dir(info, cwd, sizeof(cwd));

    const char* raw_argv0 = (argc > 0 && argv && argv[0]) ? argv[0] : "";
    char resolved_main_path[LDSO_PATH_MAX];
    const char* main_path = "<main>";
    if (raw_argv0[0] != '\0'
        && ldso_resolve_exec_path(raw_argv0, cwd, path_env, g_ldso.secure,
                                  vfs_path_exists_cb, &g_ldso,
                                  resolved_main_path,
                                  sizeof(resolved_main_path)) == 0) {
        main_path = resolved_main_path;
    }

    // Slot 0: main executable (always first in global symbol lookup order).
    g_ldso.object_count = 2U;
    if (ldso_map_vmo(&g_ldso, info->dyn_exec_vmo, main_path, 1,
                     &g_ldso.objects[0]) < 0) {
        ld_die(g_ldso.console, "failed to map main executable");
    }
    (void)sys_handle_close(info->dyn_exec_vmo);
    g_ldso.objects[0].is_main = 1;
    g_ldso.objects[0].global = 1;
    g_ldso.objects[0].nodelete = 1;
    g_ldso.objects[0].ref_count = 1;
    g_ldso.objects[0].obj_gen = ++g_ldso.obj_gen_seq;

    // Slot 1: ld-silt.so.1 itself (exports dlopen/dlsym/dlclose/dlerror).
    LdsoObject* self = &g_ldso.objects[1];
    self->used = 1;
    self->is_ldso = 1;
    self->global = 1;
    self->nodelete = 1;
    self->relocated = 1;
    self->initialized = 1;
    self->ref_count = 1;
    self->obj_gen = ++g_ldso.obj_gen_seq;
    g_ldso.dlpi_adds = 2U;
    self->has_soname = 1;
    self->load_bias = ldso_base;
    ld_strlcpy(self->path, "/lib/ld-silt.so.1", sizeof(self->path));
    ld_strlcpy(self->soname, "ld-silt.so.1", sizeof(self->soname));
    const LdsoElf64Ehdr* self_ehdr = (const LdsoElf64Ehdr*)ldso_base;
    const LdsoElf64Phdr* self_phdrs =
        (const LdsoElf64Phdr*)(ldso_base + (uintptr_t)self_ehdr->e_phoff);
    if (populate_self_segments(self, ldso_base, self_phdrs,
                               self_ehdr->e_phnum) < 0
        || ldso_parse_phdrs(self, ldso_base, self_phdrs,
                            self_ehdr->e_phnum) < 0) {
        ld_die(g_ldso.console, "failed to parse ldso headers");
    }
    if (ldso_protect_relro(self) < 0) {
        ld_die(g_ldso.console, "failed to protect ldso RELRO");
    }
    self->relro_protected = 1;

    // Load LD_PRELOAD libraries into global scope BEFORE main's DT_NEEDED
    // dependencies so interposition works (strictly skipped when secure != 0).
    size_t preloaded_slots[LDSO_MAX_OBJECTS];
    size_t preloaded_count = 0U;
    if (!g_ldso.secure && g_ldso.ld_preload[0] != '\0') {
        (void)ldso_load_preloads(&g_ldso, g_ldso.ld_preload,
                                 preloaded_slots, LDSO_MAX_OBJECTS,
                                 &preloaded_count);
    }

    // Load all DT_NEEDED dependencies of main executable in BFS order.
    for (size_t i = 0; i < g_ldso.objects[0].needed_count; i++) {
        if (ldso_load_library(&g_ldso, g_ldso.objects[0].needed[i],
                              &g_ldso.objects[0], 1, NULL) < 0) {
            ld_die(g_ldso.console, g_ldso.dlerror_buf);
        }
    }
    // Expand transitive DT_NEEDED dependencies of preloaded objects after all
    // preload roots are already placed at the front of the global search scope.
    for (size_t i = 0; i < preloaded_count; i++) {
        if (ldso_load_object_deps(&g_ldso, preloaded_slots[i], 1) < 0) {
            ld_die(g_ldso.console, g_ldso.dlerror_buf);
        }
    }
    // Bootstrap objects stay resident for the lifetime of the process.
    for (size_t i = 0; i < g_ldso.object_count; i++) {
        if (g_ldso.objects[i].used) {
            g_ldso.objects[i].nodelete = 1;
        }
    }

    ldso_fill_aux_random(&g_ldso, ldso_base);
    g_ldso.aux_hwcap = ldso_compute_hwcap();
    ldso_populate_auxv(&g_ldso, uid, euid, gid, egid,
                       main_path[0] == '/' ? main_path : raw_argv0);

    if (ldso_tls_init(&g_ldso) < 0) {
        ld_die(g_ldso.console, "failed to initialize TLS");
    }

    if (ldso_relocate_and_protect_from(&g_ldso, 0) < 0) {
        ld_die(g_ldso.console, g_ldso.dlerror_buf);
    }

    ldso_sync_link_maps(&g_ldso);
    ldso_register_dlfcn_state(&g_ldso);
    if (!ldso_find_loaded(&g_ldso, "libmusl_silt.so.1")) {
        ldso_run_init_arrays(&g_ldso, 0);
    }
    uintptr_t stack_top = ldso_alloc_main_stack();
    return (LdsoStartTarget){
        .entry = g_ldso.objects[0].entry,
        .stack_top = stack_top,
    };
}

__attribute__((used)) LDSO_NO_STACK_PROTECTOR
LdsoStartTarget _dl_start(int argc, char** argv, uintptr_t exec_info_addr,
                          uintptr_t ldso_base, const LdsoElf64Dyn* ldso_dyn,
                          uintptr_t* exec_info_slot) {
    ldso_self_relocate(ldso_base, ldso_dyn);
    ldso_init_stack_guard(ldso_base, exec_info_addr);
    return _dl_start_main(argc, argv, exec_info_addr, ldso_base, exec_info_slot);
}
