#include "ldso_internal.h"

int ldso_parse_dynamic(LdsoObject* obj, uintptr_t base,
                       const LdsoElf64Dyn* dyn) {
    if (!obj || !dyn) return -1;
    obj->dyn = dyn;
    obj->relaent = sizeof(LdsoElf64Rela);

    for (const LdsoElf64Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
            case DT_STRTAB:
                obj->strtab = (const char*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_STRSZ:
                obj->strsz = (size_t)d->d_un.d_val;
                break;
            case DT_SYMTAB:
                obj->symtab =
                    (const LdsoElf64Sym*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_RELA:
                obj->rela =
                    (const LdsoElf64Rela*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_RELASZ:
                obj->relasz = (size_t)d->d_un.d_val;
                break;
            case DT_RELAENT:
                if (d->d_un.d_val != 0) obj->relaent = (size_t)d->d_un.d_val;
                break;
            case DT_JMPREL:
                obj->jmprel =
                    (const LdsoElf64Rela*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_PLTRELSZ:
                obj->pltrelsz = (size_t)d->d_un.d_val;
                break;
            case DT_GNU_HASH:
                obj->gnu_hash =
                    (const uint32_t*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_HASH:
                obj->sysv_hash =
                    (const uint32_t*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_INIT_ARRAY:
                obj->init_array =
                    (const uintptr_t*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_INIT_ARRAYSZ:
                obj->init_arraysz = (size_t)d->d_un.d_val;
                break;
            case DT_FINI_ARRAY:
                obj->fini_array =
                    (const uintptr_t*)(base + (uintptr_t)d->d_un.d_ptr);
                break;
            case DT_FINI_ARRAYSZ:
                obj->fini_arraysz = (size_t)d->d_un.d_val;
                break;
            default:
                break;
        }
    }

    if (!obj->strtab) return 0;

    uint64_t rpath_off = UINT64_MAX;
    uint64_t runpath_off = UINT64_MAX;
    uint64_t soname_off = UINT64_MAX;
    obj->needed_count = 0;

    for (const LdsoElf64Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_NEEDED) {
            if (obj->needed_count < LDSO_MAX_NEEDED
                && (!obj->strsz || d->d_un.d_val < obj->strsz)) {
                obj->needed[obj->needed_count++] = obj->strtab + d->d_un.d_val;
            }
        } else if (d->d_tag == DT_SONAME) {
            soname_off = d->d_un.d_val;
        } else if (d->d_tag == DT_RUNPATH) {
            runpath_off = d->d_un.d_val;
        } else if (d->d_tag == DT_RPATH) {
            rpath_off = d->d_un.d_val;
        }
    }

    if (soname_off != UINT64_MAX && (!obj->strsz || soname_off < obj->strsz)) {
        ld_strlcpy(obj->soname, obj->strtab + soname_off, sizeof(obj->soname));
    }
    if (runpath_off != UINT64_MAX && (!obj->strsz || runpath_off < obj->strsz)) {
        obj->runpath = obj->strtab + runpath_off;
    } else if (rpath_off != UINT64_MAX
               && (!obj->strsz || rpath_off < obj->strsz)) {
        obj->runpath = obj->strtab + rpath_off;
    }
    return 0;
}

int ldso_parse_phdrs(LdsoObject* obj, uintptr_t base,
                     const LdsoElf64Phdr* phdrs, uint16_t phnum) {
    if (!obj || !phdrs) return -1;
    const LdsoElf64Dyn* dyn = NULL;
    const LdsoElf64Phdr* mapped_phdr = NULL;
    for (uint16_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type == PT_PHDR) {
            mapped_phdr = (const LdsoElf64Phdr*)(base + (uintptr_t)phdrs[i].p_vaddr);
        } else if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_offset == 0
                   && !mapped_phdr && phdrs[i].p_filesz >= sizeof(LdsoElf64Ehdr)) {
            const LdsoElf64Ehdr* eh =
                (const LdsoElf64Ehdr*)(base + (uintptr_t)phdrs[i].p_vaddr);
            if (eh->e_phoff <= phdrs[i].p_filesz
                && (uint64_t)phnum * sizeof(LdsoElf64Phdr)
                    <= phdrs[i].p_filesz - eh->e_phoff) {
                mapped_phdr = (const LdsoElf64Phdr*)((uintptr_t)eh + (uintptr_t)eh->e_phoff);
            }
        } else if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn = (const LdsoElf64Dyn*)(base + (uintptr_t)phdrs[i].p_vaddr);
        } else if (phdrs[i].p_type == PT_GNU_RELRO && phdrs[i].p_memsz > 0) {
            obj->relro_start = base + (uintptr_t)phdrs[i].p_vaddr;
            obj->relro_size = (size_t)phdrs[i].p_memsz;
        } else if (phdrs[i].p_type == PT_TLS && phdrs[i].p_memsz > 0) {
            obj->has_tls = 1;
            obj->tls_init_image = base + (uintptr_t)phdrs[i].p_vaddr;
            obj->tls_filesz = (size_t)phdrs[i].p_filesz;
            obj->tls_memsz = (size_t)phdrs[i].p_memsz;
            obj->tls_align = phdrs[i].p_align ? (size_t)phdrs[i].p_align : 1U;
        }
    }
    if (mapped_phdr) {
        obj->phdr = mapped_phdr;
        obj->phnum = phnum;
    }
    if (dyn) return ldso_parse_dynamic(obj, base, dyn);
    return 0;
}
