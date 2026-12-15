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

#define NSH_PT_INTERP 3U
#define NSH_ET_DYN 3U
#define NSH_EM_AARCH64 183U

static int nsh_find_interp(uint32_t vmo, char* out, size_t cap) {
    if (!vmo || !out || cap == 0) return -1;
    out[0] = '\0';
    int64_t page0 = sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, vmo, 0);
    if (page0 < (int64_t)USER_MMAP_BASE) return -1;

    const NshElf64Ehdr* hdr = (const NshElf64Ehdr*)(uintptr_t)page0;
    if (hdr->e_ident[0] != 0x7FU || hdr->e_ident[1] != 'E'
        || hdr->e_ident[2] != 'L' || hdr->e_ident[3] != 'F'
        || hdr->e_ident[4] != 2U || hdr->e_ident[5] != 1U
        || hdr->e_machine != NSH_EM_AARCH64) {
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        return -1;
    }
    if (hdr->e_type != NSH_ET_DYN
        || hdr->e_phentsize != sizeof(NshElf64Phdr)
        || hdr->e_phnum == 0 || hdr->e_phoff > USER_PAGE_SIZE
        || (uint64_t)hdr->e_phnum * sizeof(NshElf64Phdr)
               > USER_PAGE_SIZE - hdr->e_phoff) {
        (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
        return 0;
    }

    const NshElf64Phdr* phdrs =
        (const NshElf64Phdr*)((const uint8_t*)(uintptr_t)page0 + hdr->e_phoff);
    int found = 0;
    uint64_t off = 0;
    uint64_t len = 0;
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        if (phdrs[i].p_type == NSH_PT_INTERP) {
            off = phdrs[i].p_offset;
            len = phdrs[i].p_filesz;
            found = 1;
            break;
        }
    }
    (void)sys_munmap((void*)(uintptr_t)page0, USER_PAGE_SIZE);
    if (!found) return 0;
    if (len == 0 || len > cap || off > UINT64_MAX - len) return -1;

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

    uint32_t interp_vmo = nsh_open_exec_vmo(root, interp_path);
    if (!interp_vmo || neva_prepare_exec_vmo(interp_vmo) < 0) {
        if (interp_vmo) (void)sys_handle_close(interp_vmo);
        return -1;
    }
    if (sys_handle_set_flags(vmo, 0) != NEVA_STATUS_OK) {
        (void)sys_handle_close(interp_vmo);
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
    (void)sys_handle_close(interp_vmo);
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
        interp_vmo = nsh_open_exec_vmo(root, interp_path);
        if (!interp_vmo || neva_prepare_exec_vmo(interp_vmo) < 0) {
            if (interp_vmo) (void)sys_handle_close(interp_vmo);
            return -1;
        }
        if (sys_handle_set_flags(vmo, 0) != NEVA_STATUS_OK) {
            (void)sys_handle_close(interp_vmo);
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
    if (interp_vmo) (void)sys_handle_close(interp_vmo);
    return -1;
}
