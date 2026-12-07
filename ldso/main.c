#include "ldso_internal.h"

#include "libneva.h"
#include "process_image.h"

static LdsoState g_ldso;

static void extract_ld_library_path(const SiltExecInfoV3* info,
                                    char* out, size_t cap) {
    out[0] = '\0';
    if (!info) return;
    for (uint16_t i = 0; i < info->environment_count; i++) {
        const SiltExecStringV2* s = &info->environment[i];
        if ((size_t)s->offset + (size_t)s->length >= sizeof(info->strings)) {
            continue;
        }
        const char* entry = info->strings + s->offset;
        if (s->length > 16U && ld_strncmp(entry, "LD_LIBRARY_PATH=", 16U) == 0) {
            ld_strlcpy(out, entry + 16U, cap);
            return;
        }
    }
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

LdsoStartTarget _dl_start(int argc, char** argv, uintptr_t exec_info_addr,
                          uintptr_t ldso_base, const LdsoElf64Dyn* ldso_dyn) {
    (void)argc;
    (void)argv;
    ldso_self_relocate(ldso_base, ldso_dyn);

    ld_memset(&g_ldso, 0, sizeof(g_ldso));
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
    if (!info || info->magic != SILT_EXEC_INFO_MAGIC
        || info->version != SILT_EXEC_INFO_VERSION
        || info->total_size != sizeof(*info)
        || (info->dyn_flags & SILT_EXEC_DYN_FLAG_PRESENT) == 0
        || !info->dyn_exec_vmo) {
        ld_die(g_ldso.console, "missing dynamic executable handoff");
    }
    extract_ld_library_path(
        info, g_ldso.ld_library_path, sizeof(g_ldso.ld_library_path));

    // Slot 0: main executable (always first in global symbol lookup order).
    g_ldso.object_count = 2U;
    if (ldso_map_vmo(&g_ldso, info->dyn_exec_vmo, "<main>",
                     &g_ldso.objects[0]) < 0) {
        ld_die(g_ldso.console, "failed to map main executable");
    }
    (void)sys_handle_close(info->dyn_exec_vmo);
    g_ldso.objects[0].is_main = 1;
    g_ldso.objects[0].global = 1;
    g_ldso.objects[0].ref_count = 1;

    // Slot 1: ld-silt.so.1 itself (exports dlopen/dlsym/dlclose/dlerror).
    LdsoObject* self = &g_ldso.objects[1];
    self->used = 1;
    self->is_ldso = 1;
    self->global = 1;
    self->relocated = 1;
    self->initialized = 1;
    self->ref_count = 1;
    self->load_bias = ldso_base;
    ld_strlcpy(self->path, "/lib/ld-silt.so.1", sizeof(self->path));
    ld_strlcpy(self->soname, "ld-silt.so.1", sizeof(self->soname));
    const LdsoElf64Ehdr* self_ehdr = (const LdsoElf64Ehdr*)ldso_base;
    const LdsoElf64Phdr* self_phdrs =
        (const LdsoElf64Phdr*)(ldso_base + (uintptr_t)self_ehdr->e_phoff);
    (void)ldso_parse_phdrs(self, ldso_base, self_phdrs, self_ehdr->e_phnum);
    (void)ldso_protect_relro(self);

    // Load all DT_NEEDED dependencies of main executable in BFS order.
    for (size_t i = 0; i < g_ldso.objects[0].needed_count; i++) {
        if (ldso_load_library(&g_ldso, g_ldso.objects[0].needed[i],
                              g_ldso.objects[0].runpath, 1, NULL) < 0) {
            ld_die(g_ldso.console, g_ldso.dlerror_buf);
        }
    }

    if (ldso_tls_init(&g_ldso) < 0) {
        ld_die(g_ldso.console, "failed to initialize TLS");
    }

    if (ldso_relocate_and_protect_from(&g_ldso, 0) < 0) {
        ld_die(g_ldso.console, g_ldso.dlerror_buf);
    }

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
