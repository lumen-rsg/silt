#include "ldso_internal.h"

static int add_base_ptr(uintptr_t base, uint64_t offset, uintptr_t* out) {
    if (offset > (uint64_t)UINTPTR_MAX) return -1;
    if (__builtin_add_overflow(base, (uintptr_t)offset, out)) return -1;
    return 0;
}

static size_t infer_symtab_limit_from_segments(const LdsoObject* obj,
                                               uintptr_t symtab_addr) {
    uintptr_t limit_end = 0;
    for (size_t i = 0; i < obj->segment_count; i++) {
        const LdsoSegment* seg = &obj->segments[i];
        if ((seg->prot & LDSO_SEG_PROT_R) == 0U) continue;
        uintptr_t seg_end = 0;
        if (__builtin_add_overflow(seg->start, seg->len, &seg_end)) continue;
        if (symtab_addr >= seg->start && symtab_addr < seg_end) {
            limit_end = seg_end;
            break;
        }
    }
    if (limit_end <= symtab_addr) return 0;
    if (obj->strtab) {
        uintptr_t str_addr = (uintptr_t)obj->strtab;
        if (str_addr > symtab_addr && str_addr < limit_end) {
            limit_end = str_addr;
        }
    }
    return (limit_end - symtab_addr) / sizeof(LdsoElf64Sym);
}

static int validate_gnu_hash(const LdsoObject* obj, const uint32_t* h,
                             size_t* nsyms_out) {
    if (!ldso_obj_range_valid(obj, (uintptr_t)h, 4U * sizeof(uint32_t),
                              LDSO_SEG_PROT_R)) {
        return -1;
    }
    uint32_t nbuckets = h[0];
    uint32_t symoffset = h[1];
    uint32_t bloom_size = h[2];
    uint32_t bloom_shift = h[3];
    if (nbuckets == 0U || bloom_size == 0U || bloom_shift >= 32U) {
        return -1;
    }

    size_t bloom_bytes = 0;
    size_t bucket_bytes = 0;
    size_t header_bloom = 0;
    size_t fixed_bytes = 0;
    if (__builtin_mul_overflow((size_t)bloom_size, sizeof(uint64_t), &bloom_bytes)
        || __builtin_mul_overflow((size_t)nbuckets, sizeof(uint32_t),
                                  &bucket_bytes)
        || __builtin_add_overflow(4U * sizeof(uint32_t), bloom_bytes,
                                  &header_bloom)
        || __builtin_add_overflow(header_bloom, bucket_bytes, &fixed_bytes)
        || !ldso_obj_range_valid(obj, (uintptr_t)h, fixed_bytes,
                                 LDSO_SEG_PROT_R)) {
        return -1;
    }

    const uint64_t* bloom = (const uint64_t*)(const void*)(h + 4);
    const uint32_t* buckets =
        (const uint32_t*)(const void*)(bloom + bloom_size);
    const uint32_t* chains = buckets + nbuckets;

    uint32_t max_idx = 0;
    for (uint32_t b = 0; b < nbuckets; b++) {
        uint32_t idx = buckets[b];
        if (idx == 0U) continue;
        if (idx < symoffset) return -1;
        if (idx > max_idx) max_idx = idx;
    }
    if (max_idx < symoffset) {
        *nsyms_out = (size_t)symoffset;
        return 0;
    }

    uint32_t idx = max_idx;
    for (;;) {
        size_t chain_off = (size_t)(idx - symoffset);
        size_t chain_count = 0;
        size_t chain_bytes = 0;
        size_t total_bytes = 0;
        if (__builtin_add_overflow(chain_off, 1U, &chain_count)
            || __builtin_mul_overflow(chain_count, sizeof(uint32_t),
                                      &chain_bytes)
            || __builtin_add_overflow(fixed_bytes, chain_bytes, &total_bytes)
            || !ldso_obj_range_valid(obj, (uintptr_t)h, total_bytes,
                                     LDSO_SEG_PROT_R)) {
            return -1;
        }
        if ((chains[chain_off] & 1U) != 0U) {
            if (idx == UINT32_MAX) return -1;
            *nsyms_out = (size_t)idx + 1U;
            return 0;
        }
        if (idx == UINT32_MAX) return -1;
        idx++;
    }
}

static int validate_sysv_hash(const LdsoObject* obj, const uint32_t* h,
                              size_t* nchains_out) {
    if (!ldso_obj_range_valid(obj, (uintptr_t)h, 2U * sizeof(uint32_t),
                              LDSO_SEG_PROT_R)) {
        return -1;
    }
    uint32_t nbuckets = h[0];
    uint32_t nchains = h[1];
    if (nbuckets == 0U || nchains == 0U) return -1;

    size_t entries = 0;
    size_t total_bytes = 0;
    if (__builtin_add_overflow((size_t)nbuckets, (size_t)nchains, &entries)
        || __builtin_add_overflow(entries, 2U, &entries)
        || __builtin_mul_overflow(entries, sizeof(uint32_t), &total_bytes)
        || !ldso_obj_range_valid(obj, (uintptr_t)h, total_bytes,
                                 LDSO_SEG_PROT_R)) {
        return -1;
    }
    *nchains_out = (size_t)nchains;
    return 0;
}

static int validate_verdef(const LdsoObject* obj) {
    if (obj->verdef_num == 0U) return 0;
    if (!obj->verdef || !obj->strtab || obj->strsz == 0U) return -1;
    if (obj->verdef_num > 1024U) return -1;

    uintptr_t cur = (uintptr_t)obj->verdef;
    for (size_t i = 0; i < obj->verdef_num; i++) {
        if (!ldso_obj_range_valid(obj, cur, sizeof(LdsoElf64Verdef),
                                  LDSO_SEG_PROT_R)) {
            return -1;
        }
        LdsoElf64Verdef vd;
        ld_memcpy(&vd, (const void*)cur, sizeof(vd));
        if (vd.vd_version != VER_DEF_CURRENT) return -1;
        if (vd.vd_cnt == 0U || vd.vd_cnt > 256U) return -1;
        if (vd.vd_aux == 0U) return -1;

        uintptr_t aux_cur = 0;
        if (__builtin_add_overflow(cur, (uintptr_t)vd.vd_aux, &aux_cur)) {
            return -1;
        }
        for (uint16_t j = 0; j < vd.vd_cnt; j++) {
            if (!ldso_obj_range_valid(obj, aux_cur, sizeof(LdsoElf64Verdaux),
                                      LDSO_SEG_PROT_R)) {
                return -1;
            }
            LdsoElf64Verdaux vda;
            ld_memcpy(&vda, (const void*)aux_cur, sizeof(vda));
            if ((size_t)vda.vda_name >= obj->strsz) return -1;
            if ((uint16_t)(j + 1U) < vd.vd_cnt) {
                if (vda.vda_next == 0U
                    || __builtin_add_overflow(aux_cur, (uintptr_t)vda.vda_next,
                                              &aux_cur)) {
                    return -1;
                }
            }
        }
        if (i + 1U < obj->verdef_num) {
            if (vd.vd_next == 0U
                || __builtin_add_overflow(cur, (uintptr_t)vd.vd_next, &cur)) {
                return -1;
            }
        }
    }
    return 0;
}

static int validate_verneed(const LdsoObject* obj) {
    if (obj->verneed_num == 0U) return 0;
    if (!obj->verneed || !obj->strtab || obj->strsz == 0U) return -1;
    if (obj->verneed_num > 1024U) return -1;

    uintptr_t cur = (uintptr_t)obj->verneed;
    for (size_t i = 0; i < obj->verneed_num; i++) {
        if (!ldso_obj_range_valid(obj, cur, sizeof(LdsoElf64Verneed),
                                  LDSO_SEG_PROT_R)) {
            return -1;
        }
        LdsoElf64Verneed vn;
        ld_memcpy(&vn, (const void*)cur, sizeof(vn));
        if (vn.vn_version != VER_NEED_CURRENT) return -1;
        if ((size_t)vn.vn_file >= obj->strsz) return -1;
        if (vn.vn_cnt > 256U) return -1;

        if (vn.vn_cnt > 0U) {
            uintptr_t aux_cur = 0;
            if (vn.vn_aux == 0U
                || __builtin_add_overflow(cur, (uintptr_t)vn.vn_aux, &aux_cur)) {
                return -1;
            }
            for (uint16_t j = 0; j < vn.vn_cnt; j++) {
                if (!ldso_obj_range_valid(obj, aux_cur, sizeof(LdsoElf64Vernaux),
                                          LDSO_SEG_PROT_R)) {
                    return -1;
                }
                LdsoElf64Vernaux vna;
                ld_memcpy(&vna, (const void*)aux_cur, sizeof(vna));
                if ((size_t)vna.vna_name >= obj->strsz) return -1;
                if ((uint16_t)(j + 1U) < vn.vn_cnt) {
                    if (vna.vna_next == 0U
                        || __builtin_add_overflow(aux_cur,
                                                  (uintptr_t)vna.vna_next,
                                                  &aux_cur)) {
                        return -1;
                    }
                }
            }
        }
        if (i + 1U < obj->verneed_num) {
            if (vn.vn_next == 0U
                || __builtin_add_overflow(cur, (uintptr_t)vn.vn_next, &cur)) {
                return -1;
            }
        }
    }
    return 0;
}

int ldso_parse_dynamic(LdsoObject* obj, uintptr_t base,
                       const LdsoElf64Dyn* dyn) {
    if (!obj || !dyn) return -1;
    obj->dyn = dyn;
    obj->relaent = sizeof(LdsoElf64Rela);
    obj->sym_count = 0;
    obj->init_fn = 0;
    obj->fini_fn = 0;
    obj->rpath = NULL;
    obj->runpath = NULL;
    obj->versym = NULL;
    obj->verdef = NULL;
    obj->verdef_num = 0;
    obj->verneed = NULL;
    obj->verneed_num = 0;

    size_t syment = sizeof(LdsoElf64Sym);
    size_t dyn_count = 0;
    int saw_null = 0;

    for (const LdsoElf64Dyn* d = dyn;; d++) {
        if (!ldso_obj_range_valid(obj, (uintptr_t)d, sizeof(*d),
                                  LDSO_SEG_PROT_R)) {
            return -1;
        }
        if (d->d_tag == DT_NULL) {
            saw_null = 1;
            break;
        }
        if (++dyn_count > 4096U) return -1;

        uintptr_t ptr = 0;
        switch (d->d_tag) {
            case DT_STRTAB:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->strtab = (const char*)ptr;
                break;
            case DT_STRSZ:
                obj->strsz = (size_t)d->d_un.d_val;
                break;
            case DT_SYMTAB:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->symtab = (const LdsoElf64Sym*)ptr;
                break;
            case DT_SYMENT:
                syment = (size_t)d->d_un.d_val;
                break;
            case DT_RELA:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->rela = (const LdsoElf64Rela*)ptr;
                break;
            case DT_RELASZ:
                obj->relasz = (size_t)d->d_un.d_val;
                break;
            case DT_RELAENT:
                if (d->d_un.d_val != 0) obj->relaent = (size_t)d->d_un.d_val;
                break;
            case DT_JMPREL:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->jmprel = (const LdsoElf64Rela*)ptr;
                break;
            case DT_PLTRELSZ:
                obj->pltrelsz = (size_t)d->d_un.d_val;
                break;
            case DT_GNU_HASH:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->gnu_hash = (const uint32_t*)ptr;
                break;
            case DT_HASH:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->sysv_hash = (const uint32_t*)ptr;
                break;
            case DT_INIT:
                if (d->d_un.d_ptr != 0U) {
                    if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                    obj->init_fn = ptr;
                }
                break;
            case DT_FINI:
                if (d->d_un.d_ptr != 0U) {
                    if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                    obj->fini_fn = ptr;
                }
                break;
            case DT_INIT_ARRAY:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->init_array = (const uintptr_t*)ptr;
                break;
            case DT_INIT_ARRAYSZ:
                obj->init_arraysz = (size_t)d->d_un.d_val;
                break;
            case DT_FINI_ARRAY:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->fini_array = (const uintptr_t*)ptr;
                break;
            case DT_FINI_ARRAYSZ:
                obj->fini_arraysz = (size_t)d->d_un.d_val;
                break;
            case DT_FLAGS_1:
                if ((d->d_un.d_val & DF_1_NODELETE) != 0U) {
                    obj->nodelete = 1;
                }
                break;
            case DT_VERSYM:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->versym = (const uint16_t*)ptr;
                break;
            case DT_VERDEF:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->verdef = (const LdsoElf64Verdef*)ptr;
                break;
            case DT_VERDEFNUM:
                obj->verdef_num = (size_t)d->d_un.d_val;
                break;
            case DT_VERNEED:
                if (add_base_ptr(base, d->d_un.d_ptr, &ptr) < 0) return -1;
                obj->verneed = (const LdsoElf64Verneed*)ptr;
                break;
            case DT_VERNEEDNUM:
                obj->verneed_num = (size_t)d->d_un.d_val;
                break;
            default:
                break;
        }
    }
    if (!saw_null) return -1;

    if (obj->symtab && syment != sizeof(LdsoElf64Sym)) return -1;
    if (obj->strtab) {
        if (obj->strsz == 0U
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->strtab, obj->strsz,
                                     LDSO_SEG_PROT_R)
            || obj->strtab[obj->strsz - 1U] != '\0') {
            return -1;
        }
    }
    if (obj->relasz > 0U) {
        if (!obj->rela || obj->relaent < sizeof(LdsoElf64Rela)
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->rela, obj->relasz,
                                     LDSO_SEG_PROT_R)) {
            return -1;
        }
    }
    if (obj->pltrelsz > 0U) {
        if (!obj->jmprel
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->jmprel, obj->pltrelsz,
                                     LDSO_SEG_PROT_R)) {
            return -1;
        }
    }
    if (obj->init_arraysz > 0U) {
        if (!obj->init_array || (obj->init_arraysz % sizeof(uintptr_t)) != 0U
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->init_array,
                                     obj->init_arraysz, LDSO_SEG_PROT_R)) {
            return -1;
        }
    }
    if (obj->fini_arraysz > 0U) {
        if (!obj->fini_array || (obj->fini_arraysz % sizeof(uintptr_t)) != 0U
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->fini_array,
                                     obj->fini_arraysz, LDSO_SEG_PROT_R)) {
            return -1;
        }
    }
    if (obj->init_fn != 0U
        && !ldso_obj_range_valid(obj, obj->init_fn, 4U, LDSO_SEG_PROT_X)) {
        return -1;
    }
    if (obj->fini_fn != 0U
        && !ldso_obj_range_valid(obj, obj->fini_fn, 4U, LDSO_SEG_PROT_X)) {
        return -1;
    }

    size_t sysv_nsyms = 0;
    size_t gnu_nsyms = 0;
    if (obj->sysv_hash) {
        if (!obj->symtab
            || validate_sysv_hash(obj, obj->sysv_hash, &sysv_nsyms) < 0) {
            return -1;
        }
    }
    if (obj->gnu_hash) {
        if (!obj->symtab
            || validate_gnu_hash(obj, obj->gnu_hash, &gnu_nsyms) < 0) {
            return -1;
        }
    }
    if (obj->symtab) {
        size_t sym_count = 0;
        if (obj->sysv_hash && obj->gnu_hash) {
            if (gnu_nsyms > sysv_nsyms) return -1;
            sym_count = sysv_nsyms;
        } else if (obj->sysv_hash) {
            sym_count = sysv_nsyms;
        } else if (obj->gnu_hash) {
            sym_count = gnu_nsyms;
        } else {
            sym_count = infer_symtab_limit_from_segments(
                obj, (uintptr_t)obj->symtab);
        }
        size_t sym_bytes = 0;
        if (sym_count == 0U
            || __builtin_mul_overflow(sym_count, sizeof(LdsoElf64Sym),
                                      &sym_bytes)
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->symtab, sym_bytes,
                                     LDSO_SEG_PROT_R)) {
            return -1;
        }
        obj->sym_count = sym_count;
    }

    if (obj->versym) {
        size_t versym_bytes = 0;
        if (!obj->symtab || obj->sym_count == 0U
            || __builtin_mul_overflow(obj->sym_count, sizeof(uint16_t),
                                      &versym_bytes)
            || !ldso_obj_range_valid(obj, (uintptr_t)obj->versym, versym_bytes,
                                     LDSO_SEG_PROT_R)) {
            return -1;
        }
    }
    if (obj->verdef_num == 0U) {
        obj->verdef = NULL;
    } else if (validate_verdef(obj) < 0) {
        return -1;
    }
    if (obj->verneed_num == 0U) {
        obj->verneed = NULL;
    } else if (validate_verneed(obj) < 0) {
        return -1;
    }

    if (!obj->strtab) return 0;

    uint64_t rpath_off = UINT64_MAX;
    uint64_t runpath_off = UINT64_MAX;
    uint64_t soname_off = UINT64_MAX;
    obj->needed_count = 0;

    for (const LdsoElf64Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_NEEDED) {
            if (d->d_un.d_val >= obj->strsz) return -1;
            if (obj->needed_count >= LDSO_MAX_NEEDED) return -1;
            obj->needed[obj->needed_count++] = obj->strtab + d->d_un.d_val;
        } else if (d->d_tag == DT_SONAME) {
            if (d->d_un.d_val >= obj->strsz) return -1;
            soname_off = d->d_un.d_val;
        } else if (d->d_tag == DT_RUNPATH) {
            if (d->d_un.d_val >= obj->strsz) return -1;
            runpath_off = d->d_un.d_val;
        } else if (d->d_tag == DT_RPATH) {
            if (d->d_un.d_val >= obj->strsz) return -1;
            rpath_off = d->d_un.d_val;
        }
    }

    if (soname_off != UINT64_MAX) {
        ld_strlcpy(obj->soname, obj->strtab + soname_off, sizeof(obj->soname));
        obj->has_soname = 1;
    }
    if (runpath_off != UINT64_MAX) {
        obj->runpath = obj->strtab + runpath_off;
    }
    if (rpath_off != UINT64_MAX) {
        obj->rpath = obj->strtab + rpath_off;
    }
    return 0;
}

int ldso_parse_phdrs(LdsoObject* obj, uintptr_t base,
                     const LdsoElf64Phdr* phdrs, uint16_t phnum) {
    if (!obj || !phdrs) return -1;
    const LdsoElf64Dyn* dyn = NULL;
    const LdsoElf64Phdr* mapped_phdr = NULL;
    size_t phdr_bytes = (size_t)phnum * sizeof(LdsoElf64Phdr);

    for (uint16_t i = 0; i < phnum; i++) {
        uintptr_t va = 0;
        if (phdrs[i].p_type == PT_PHDR) {
            if (add_base_ptr(base, phdrs[i].p_vaddr, &va) < 0
                || !ldso_obj_range_valid(obj, va, phdr_bytes, LDSO_SEG_PROT_R)) {
                return -1;
            }
            mapped_phdr = (const LdsoElf64Phdr*)va;
        } else if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_offset == 0
                   && !mapped_phdr && phdrs[i].p_filesz >= sizeof(LdsoElf64Ehdr)) {
            if (add_base_ptr(base, phdrs[i].p_vaddr, &va) < 0) return -1;
            if (ldso_obj_range_valid(obj, va, sizeof(LdsoElf64Ehdr),
                                     LDSO_SEG_PROT_R)) {
                const LdsoElf64Ehdr* eh = (const LdsoElf64Ehdr*)va;
                uintptr_t ph_va = 0;
                if (eh->e_phoff <= phdrs[i].p_filesz
                    && (uint64_t)phnum * sizeof(LdsoElf64Phdr)
                           <= phdrs[i].p_filesz - eh->e_phoff
                    && !__builtin_add_overflow(va, (uintptr_t)eh->e_phoff,
                                               &ph_va)
                    && ldso_obj_range_valid(obj, ph_va, phdr_bytes,
                                            LDSO_SEG_PROT_R)) {
                    mapped_phdr = (const LdsoElf64Phdr*)ph_va;
                }
            }
        } else if (phdrs[i].p_type == PT_DYNAMIC) {
            if (add_base_ptr(base, phdrs[i].p_vaddr, &va) < 0
                || !ldso_obj_range_valid(obj, va, sizeof(LdsoElf64Dyn),
                                         LDSO_SEG_PROT_R)) {
                return -1;
            }
            if (phdrs[i].p_memsz > 0U
                && !ldso_obj_range_valid(obj, va, (size_t)phdrs[i].p_memsz,
                                         LDSO_SEG_PROT_R)) {
                return -1;
            }
            dyn = (const LdsoElf64Dyn*)va;
        } else if (phdrs[i].p_type == PT_GNU_RELRO && phdrs[i].p_memsz > 0) {
            if (phdrs[i].p_memsz > (uint64_t)SIZE_MAX
                || add_base_ptr(base, phdrs[i].p_vaddr, &va) < 0
                || !ldso_obj_range_valid(obj, va, (size_t)phdrs[i].p_memsz,
                                         LDSO_SEG_PROT_R)) {
                return -1;
            }
            obj->relro_start = va;
            obj->relro_size = (size_t)phdrs[i].p_memsz;
        } else if (phdrs[i].p_type == PT_TLS
                   && (phdrs[i].p_memsz > 0 || phdrs[i].p_filesz > 0)) {
            if (phdrs[i].p_filesz > phdrs[i].p_memsz
                || phdrs[i].p_memsz > (uint64_t)SIZE_MAX
                || phdrs[i].p_align > (uint64_t)SIZE_MAX
                || (phdrs[i].p_align != 0U
                    && (phdrs[i].p_align & (phdrs[i].p_align - 1U)) != 0U)
                || add_base_ptr(base, phdrs[i].p_vaddr, &va) < 0) {
                return -1;
            }
            if (phdrs[i].p_filesz > 0U
                && !ldso_obj_range_valid(obj, va, (size_t)phdrs[i].p_filesz,
                                         LDSO_SEG_PROT_R)) {
                return -1;
            }
            obj->has_tls = 1;
            obj->tls_init_image = va;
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
