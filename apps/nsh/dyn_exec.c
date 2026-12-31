#include "nsh_internal.h"
#include "process_image.h"

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} NshElf64Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} NshElf64Phdr;

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} NshElf32Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} NshElf32Phdr;

#define NSH_ELF_CLASS32 1U
#define NSH_ELF_CLASS64 2U
#define NSH_PT_INTERP 3U
#define NSH_ET_DYN 3U
#define NSH_EM_MIPS 8U
#define NSH_EM_AARCH64 183U

static int nsh_find_interp(uint32_t vmo, char* out, size_t cap) {
    if (!vmo || !out || cap == 0) return -1;
    out[0] = '\0';
    int64_t page0 = sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, vmo, 0);
    if (page0 < (int64_t)USER_MMAP_BASE) return -1;

    const uint8_t* bytes = (const uint8_t*)(uintptr_t)page0;
    if (bytes[0] != 0x7FU || bytes[1] != 'E'
        || bytes[2] != 'L' || bytes[3] != 'F'
        || bytes[5] != 1U) {
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        return -1;
    }

    int found = 0;
    uint64_t off = 0;
    uint64_t len = 0;
    if (bytes[4] == NSH_ELF_CLASS64) {
        NshElf64Ehdr hdr;
        memcpy(&hdr, bytes, sizeof(hdr));
        if (hdr.e_machine != NSH_EM_AARCH64) {
            (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
            return -1;
        }
        if (hdr.e_type != NSH_ET_DYN
            || hdr.e_phentsize != sizeof(NshElf64Phdr)
            || hdr.e_phnum == 0 || hdr.e_phoff > USER_PAGE_SIZE
            || (uint64_t)hdr.e_phnum * sizeof(NshElf64Phdr)
                   > USER_PAGE_SIZE - hdr.e_phoff) {
            (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
            return 0;
        }
        for (uint16_t i = 0; i < hdr.e_phnum; i++) {
            NshElf64Phdr ph;
            memcpy(&ph, bytes + hdr.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
            if (ph.p_type == NSH_PT_INTERP) {
                off = ph.p_offset;
                len = ph.p_filesz;
                found = 1;
                break;
            }
        }
    } else if (bytes[4] == NSH_ELF_CLASS32) {
        NshElf32Ehdr hdr32;
        memcpy(&hdr32, bytes, sizeof(hdr32));
        if (hdr32.e_machine != NSH_EM_MIPS) {
            (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
            return -1;
        }
        if (hdr32.e_type != NSH_ET_DYN
            || hdr32.e_phentsize != sizeof(NshElf32Phdr)
            || hdr32.e_phnum == 0 || hdr32.e_phoff > USER_PAGE_SIZE
            || (uint64_t)hdr32.e_phnum * sizeof(NshElf32Phdr)
                   > USER_PAGE_SIZE - hdr32.e_phoff) {
            (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
            return 0;
        }
        for (uint16_t i = 0; i < hdr32.e_phnum; i++) {
            NshElf32Phdr ph32;
            memcpy(&ph32, bytes + hdr32.e_phoff + (size_t)i * sizeof(ph32),
                   sizeof(ph32));
            if (ph32.p_type == NSH_PT_INTERP) {
                off = ph32.p_offset;
                len = ph32.p_filesz;
                found = 1;
                break;
            }
        }
    } else {
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        return -1;
    }
    if (!found) {
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        return 0;
    }
    if (len == 0 || len > cap || off > UINT64_MAX - len) {
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        return -1;
    }
    // Fast path (APP-04): PT_INTERP almost always resides inside page 0; read
    // it directly before unmapping to avoid a redundant second mmap/munmap.
    if (off <= USER_PAGE_SIZE && len <= USER_PAGE_SIZE - off) {
        memcpy(out, bytes + off, (size_t)len);
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        out[len - 1U] = '\0';
        return out[0] == '/' ? 1 : -1;
    }
    (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);

    uint64_t page_off = off & ~(uint64_t)(USER_PAGE_SIZE - 1U);
    size_t in_page = (size_t)(off - page_off);
    size_t map_len = ((in_page + (size_t)len + USER_PAGE_SIZE - 1U)
                      & ~(size_t)(USER_PAGE_SIZE - 1U));
    int64_t interp_page = sys_mmap_raw(
        NULL, map_len, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, vmo, page_off);
    if (interp_page < (int64_t)USER_MMAP_BASE) return -1;
    memcpy(out, (const uint8_t*)(uintptr_t)interp_page + in_page, (size_t)len);
    (void)sys_munmap((void*)(uintptr_t)interp_page, map_len);
    out[len - 1U] = '\0';
    return out[0] == '/' ? 1 : -1;
}

static uint32_t g_nsh_interp_vmo;
static char g_nsh_interp_path[NEVA_FS_PATH_MAX + 1U];

static uint32_t nsh_acquire_interp_vmo(uint32_t root, const char* interp_path) {
    if (g_nsh_interp_vmo && strcmp(g_nsh_interp_path, interp_path) == 0) {
        return g_nsh_interp_vmo;
    }
    uint32_t vmo = nsh_open_exec_vmo(root, interp_path);
    if (!vmo || neva_prepare_exec_vmo(vmo) < 0) {
        if (vmo) (void)sys_handle_close(vmo);
        return 0;
    }
    if (sys_handle_set_flags(vmo, HANDLE_FLAG_CLOEXEC) == NEVA_STATUS_OK) {
        if (g_nsh_interp_vmo) (void)sys_handle_close(g_nsh_interp_vmo);
        g_nsh_interp_vmo = vmo;
        size_t len = strlen(interp_path);
        if (len >= sizeof(g_nsh_interp_path)) len = sizeof(g_nsh_interp_path) - 1U;
        memcpy(g_nsh_interp_path, interp_path, len);
        g_nsh_interp_path[len] = '\0';
    }
    return vmo;
}

static void nsh_release_interp_vmo_on_failure(uint32_t interp_vmo) {
    if (!interp_vmo) return;
    if (interp_vmo == g_nsh_interp_vmo) {
        g_nsh_interp_vmo = 0;
        g_nsh_interp_path[0] = '\0';
    }
    (void)sys_handle_close(interp_vmo);
}

int nsh_exec_vmo_vector(uint32_t root, uint32_t vmo,
                        const char* arguments, size_t argument_length,
                        uint16_t argument_count) {
    char interp_path[NEVA_FS_PATH_MAX + 1U];
    int has_interp = nsh_find_interp(vmo, interp_path, sizeof(interp_path));
    if (has_interp < 0) return -1;
    if (has_interp == 0) {
        if (neva_prepare_exec_vmo(vmo) < 0) return -1;
        sys_exec_handle_vector(vmo, arguments, argument_length, argument_count);
        return -1;
    }

    uint32_t interp_vmo = nsh_acquire_interp_vmo(root, interp_path);
    if (!interp_vmo) return -1;
    if (sys_handle_set_flags(vmo, 0) != NEVA_STATUS_OK) {
        return -1;
    }

    static SiltExecInfoV3 info;
    memset(&info, 0, sizeof(info));
    info.magic = SILT_EXEC_INFO_MAGIC;
    info.version = SILT_EXEC_INFO_VERSION;
    info.total_size = sizeof(info);
    info.dyn_exec_vmo = vmo;
    info.dyn_flags = SILT_EXEC_DYN_FLAG_PRESENT
        | SILT_EXEC_DYN_FLAG_NO_POSIX_STATE;
    (void)sys_exec_image(interp_vmo, arguments, argument_length,
                         argument_count, &info, sizeof(info));
    nsh_release_interp_vmo_on_failure(interp_vmo);
    return -1;
}

int nsh_exec_vmo_vector_env(uint32_t root, uint32_t vmo,
                            const char* arguments, size_t argument_length,
                            uint16_t argument_count,
                            const char* const* envp, uint16_t env_count) {
    char interp_path[NEVA_FS_PATH_MAX + 1U];
    int has_interp = nsh_find_interp(vmo, interp_path, sizeof(interp_path));
    if (has_interp < 0) return -1;

    uint32_t exec_target = vmo;
    uint32_t interp_vmo = 0;
    if (has_interp > 0) {
        interp_vmo = nsh_acquire_interp_vmo(root, interp_path);
        if (!interp_vmo) return -1;
        if (sys_handle_set_flags(vmo, 0) != NEVA_STATUS_OK) {
            return -1;
        }
        exec_target = interp_vmo;
    } else if (neva_prepare_exec_vmo(vmo) < 0) {
        return -1;
    }

    static SiltExecInfoV3 info;
    memset(&info, 0, sizeof(info));
    info.magic = SILT_EXEC_INFO_MAGIC;
    info.version = SILT_EXEC_INFO_VERSION;
    info.total_size = sizeof(info);
    info.creation_mask = 022U;
    if (has_interp > 0) {
        info.dyn_exec_vmo = vmo;
        info.dyn_flags = SILT_EXEC_DYN_FLAG_PRESENT;
    }
    if (silt_exec_string_append(
            &info, "/", 1U, &info.working_directory.offset) == 0) {
        info.working_directory.length = 1U;
    }
    if (envp) {
        for (uint16_t i = 0; i < env_count && i < SILT_EXEC_ENVIRONMENT_MAX; i++) {
            if (!envp[i]) break;
            size_t len = strlen(envp[i]);
            if (silt_exec_string_append(
                    &info, envp[i], len, &info.environment[i].offset) < 0) {
                break;
            }
            info.environment[i].length = (uint16_t)len;
            info.environment_count++;
        }
    }
    (void)sys_exec_image(exec_target, arguments, argument_length,
                         argument_count, &info, sizeof(info));
    nsh_release_interp_vmo_on_failure(interp_vmo);
    return -1;
}
