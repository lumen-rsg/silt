#include "ldso_internal.h"

LDSO_NO_STACK_PROTECTOR
void ldso_self_relocate(uintptr_t base, const LdsoElf64Dyn* dyn) {
    if (!dyn) return;
    uintptr_t rela_addr = 0;
    size_t relasz = 0;
    size_t relaent = sizeof(LdsoElf64Rela);
    for (const LdsoElf64Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_RELA) rela_addr = base + (uintptr_t)d->d_un.d_ptr;
        else if (d->d_tag == DT_RELASZ) relasz = (size_t)d->d_un.d_val;
        else if (d->d_tag == DT_RELAENT && d->d_un.d_val >= sizeof(LdsoElf64Rela)) {
            relaent = (size_t)d->d_un.d_val;
        }
    }
    if (!rela_addr || !relasz) return;
    for (size_t off = 0; off <= relasz && relasz - off >= sizeof(LdsoElf64Rela);) {
        const LdsoElf64Rela* r = (const LdsoElf64Rela*)(rela_addr + off);
        if (ELF64_R_TYPE(r->r_info) == R_AARCH64_RELATIVE) {
            uint64_t* target = (uint64_t*)(base + (uintptr_t)r->r_offset);
            *target = (uint64_t)base + (uint64_t)r->r_addend;
        }
        if (relasz - off < relaent) break;
        off += relaent;
    }
}

static inline void write_u64(uintptr_t addr, uint64_t value) {
    __builtin_memcpy((void*)addr, &value, sizeof(value));
}

static inline void init_rw_seg_cache(const LdsoObject* obj,
                                     uintptr_t* rw_start, uintptr_t* rw_end) {
    *rw_start = 0;
    *rw_end = 0;
    for (size_t i = 0; i < obj->segment_count && i < LDSO_MAX_SEGMENTS; i++) {
        const LdsoSegment* seg = &obj->segments[i];
        if ((seg->prot & LDSO_SEG_PROT_W) != 0U && seg->len > 0U) {
            uintptr_t end = 0;
            if (!__builtin_add_overflow(seg->start, seg->len, &end)) {
                *rw_start = seg->start;
                *rw_end = end;
                return;
            }
        }
    }
}

static inline int reloc_range_writable(const LdsoObject* obj, uintptr_t addr,
                                       size_t len, uintptr_t* rw_start,
                                       uintptr_t* rw_end) {
    uintptr_t s = *rw_start;
    uintptr_t e = *rw_end;
    if (__builtin_expect(addr >= s && e > s && len <= e - s && addr <= e - len, 1)) {
        return 1;
    }
    for (size_t i = 0; i < obj->segment_count && i < LDSO_MAX_SEGMENTS; i++) {
        const LdsoSegment* seg = &obj->segments[i];
        if ((seg->prot & LDSO_SEG_PROT_W) == 0U || seg->len == 0U) continue;
        uintptr_t seg_end = 0;
        if (__builtin_add_overflow(seg->start, seg->len, &seg_end)) continue;
        if (addr >= seg->start && len <= seg->len && addr <= seg_end - len) {
            *rw_start = seg->start;
            *rw_end = seg_end;
            return 1;
        }
    }
    return ldso_obj_range_valid(obj, addr, len, LDSO_SEG_PROT_W);
}

static int apply_rela_table(LdsoState* state, LdsoObject* obj,
                            const LdsoElf64Rela* table, size_t size_bytes,
                            size_t ent_size, LdsoResolveFn resolve,
                            int irelative_pass, int* saw_irelative_out) {
    if (!table || !size_bytes) return 0;
    if (ent_size < sizeof(LdsoElf64Rela)) ent_size = sizeof(LdsoElf64Rela);
    uintptr_t load_bias = obj->load_bias;
    uintptr_t rw_start = 0;
    uintptr_t rw_end = 0;
    init_rw_seg_cache(obj, &rw_start, &rw_end);

    size_t off = 0;
    if (!irelative_pass && ent_size == sizeof(LdsoElf64Rela)
        && rw_end > rw_start && (rw_end - rw_start) >= sizeof(uint64_t)) {
        size_t count = size_bytes / sizeof(LdsoElf64Rela);
        size_t idx = 0;
        for (; idx < count; idx++) {
            const LdsoElf64Rela* r = &table[idx];
            if (ELF64_R_TYPE(r->r_info) != R_AARCH64_RELATIVE) break;
            uintptr_t target_addr = 0;
            if (r->r_offset > (uint64_t)UINTPTR_MAX
                || __builtin_add_overflow(load_bias, (uintptr_t)r->r_offset,
                                          &target_addr)) {
                ld_set_error(state, "relocation address overflow in ", obj->soname);
                return -1;
            }
            if (__builtin_expect(
                    !(target_addr >= rw_start
                      && target_addr <= rw_end - sizeof(uint64_t)), 0)
                && !reloc_range_writable(obj, target_addr, sizeof(uint64_t),
                                         &rw_start, &rw_end)) {
                ld_set_error(state, "relocation target out of bounds in ",
                             obj->soname);
                return -1;
            }
            write_u64(target_addr, (uint64_t)load_bias + (uint64_t)r->r_addend);
        }
        off = idx * sizeof(LdsoElf64Rela);
    }

    for (;
         off <= size_bytes && size_bytes - off >= sizeof(LdsoElf64Rela);) {
        const LdsoElf64Rela* r =
            (const LdsoElf64Rela*)((const uint8_t*)table + off);
        uint32_t type = ELF64_R_TYPE(r->r_info);
        uint32_t sym_idx = ELF64_R_SYM(r->r_info);

        if (type == R_AARCH64_NONE) {
            if (size_bytes - off < ent_size) break;
            off += ent_size;
            continue;
        }

        if (!irelative_pass && type == R_AARCH64_IRELATIVE) {
            if (saw_irelative_out) *saw_irelative_out = 1;
            if (size_bytes - off < ent_size) break;
            off += ent_size;
            continue;
        }
        if (irelative_pass && type != R_AARCH64_IRELATIVE) {
            if (size_bytes - off < ent_size) break;
            off += ent_size;
            continue;
        }

        uintptr_t target_addr = 0;
        if (r->r_offset > (uint64_t)UINTPTR_MAX
            || __builtin_add_overflow(load_bias, (uintptr_t)r->r_offset,
                                      &target_addr)) {
            ld_set_error(state, "relocation address overflow in ", obj->soname);
            return -1;
        }

        if (type == R_AARCH64_RELATIVE) {
            if (!reloc_range_writable(obj, target_addr, sizeof(uint64_t),
                                      &rw_start, &rw_end)) {
                ld_set_error(state, "relocation target out of bounds in ",
                             obj->soname);
                return -1;
            }
            write_u64(target_addr, (uint64_t)load_bias + (uint64_t)r->r_addend);
            if (size_bytes - off < ent_size) break;
            off += ent_size;
            continue;
        }

        if (type == R_AARCH64_IRELATIVE) {
            if (!reloc_range_writable(obj, target_addr, sizeof(uint64_t),
                                      &rw_start, &rw_end)) {
                ld_set_error(state, "IFUNC target out of bounds in ",
                             obj->soname);
                return -1;
            }
            uintptr_t resolver_addr =
                (uintptr_t)((uint64_t)load_bias + (uint64_t)r->r_addend);
            if (!ldso_obj_range_valid(obj, resolver_addr, 4U, LDSO_SEG_PROT_X)) {
                ld_set_error(state, "IFUNC resolver out of bounds in ",
                             obj->soname);
                return -1;
            }
            typedef uintptr_t (*IfuncResolver)(uint64_t hwcap);
            IfuncResolver fn = (IfuncResolver)resolver_addr;
            uint64_t hwcap = state ? state->aux_hwcap : 0ULL;
            write_u64(target_addr, (uint64_t)fn(hwcap));
            if (size_bytes - off < ent_size) break;
            off += ent_size;
            continue;
        }

        size_t write_len = (type == R_AARCH64_TLSDESC)
            ? (2U * sizeof(uint64_t)) : sizeof(uint64_t);
        if (type != R_AARCH64_COPY
            && !reloc_range_writable(obj, target_addr, write_len,
                                     &rw_start, &rw_end)) {
            ld_set_error(state, "relocation target out of bounds in ",
                         obj->soname);
            return -1;
        }

        if (!obj->symtab || !obj->strtab || obj->strsz == 0U
            || obj->sym_count == 0U) {
            ld_set_error(state, "missing symtab/strtab in ", obj->soname);
            return -1;
        }
        if ((size_t)sym_idx >= obj->sym_count) {
            ld_set_error(state, "relocation symbol index out of range in ",
                         obj->soname);
            return -1;
        }
        const LdsoElf64Sym* ref_sym = &obj->symtab[sym_idx];
        if ((size_t)ref_sym->st_name >= obj->strsz) {
            ld_set_error(state, "relocation symbol name out of range in ",
                         obj->soname);
            return -1;
        }
        const char* sym_name = obj->strtab + ref_sym->st_name;
        uint64_t sym_addr = 0;
        const LdsoElf64Sym* def_sym = NULL;
        const LdsoObject* def_obj = NULL;
        int skip_main = (type == R_AARCH64_COPY);
        int is_tls_reloc = (type == R_AARCH64_TLS_TPREL
                            || type == R_AARCH64_TLS_DTPMOD
                            || type == R_AARCH64_TLS_DTPREL
                            || type == R_AARCH64_TLSDESC);

        if (sym_idx != 0U) {
            LdsoSymVersion sym_ver;
            const LdsoSymVersion* ver_ptr =
                ldso_get_sym_version(obj, sym_idx, &sym_ver) ? &sym_ver : NULL;
            if (resolve(state, obj, sym_name, ver_ptr, skip_main,
                        &sym_addr, &def_sym, &def_obj) < 0) {
                if (!is_tls_reloc && ELF64_ST_BIND(ref_sym->st_info) == STB_WEAK) {
                    sym_addr = 0;
                } else {
                    ld_set_error(state, "undefined symbol: ", sym_name);
                    return -1;
                }
            }
        } else if (is_tls_reloc) {
            def_obj = obj;
        }

        uint64_t tls_sym_val = def_sym ? def_sym->st_value : 0;
        if (is_tls_reloc && (!def_obj || !def_obj->has_tls)) {
            ld_set_error(state, "missing TLS block for ", obj->soname);
            return -1;
        }

#ifndef LDSO_HOST_TEST
        if (!obj->is_ldso && sym_idx != 0U && sym_addr != 0U
            && r->r_addend == 0
            && (type == R_AARCH64_JUMP_SLOT || type == R_AARCH64_GLOB_DAT
                || type == R_AARCH64_ABS64)) {
            if (ld_strcmp(sym_name, "__cxa_atexit") == 0 && def_obj != obj) {
                if (!state->real_cxa_atexit) {
                    state->real_cxa_atexit = (uintptr_t)sym_addr;
                }
                sym_addr = (uint64_t)(uintptr_t)&ldso_cxa_atexit_wrapper;
            } else if (ld_strcmp(sym_name, "atexit") == 0 && def_obj != obj) {
                if (!state->real_atexit) {
                    state->real_atexit = (uintptr_t)sym_addr;
                }
                sym_addr = (uint64_t)(uintptr_t)&ldso_atexit_wrapper;
            } else if (ld_strcmp(sym_name, "__cxa_thread_atexit") == 0
                       || ld_strcmp(sym_name, "__cxa_thread_atexit_impl") == 0) {
                obj->nodelete = 1;
            }
        }
#endif

        switch (type) {
            case R_AARCH64_ABS64:
            case R_AARCH64_GLOB_DAT:
            case R_AARCH64_JUMP_SLOT:
                write_u64(target_addr, sym_addr + (uint64_t)r->r_addend);
                break;
            case R_AARCH64_COPY:
                if (sym_addr != 0 && ref_sym->st_size > 0) {
                    if (ref_sym->st_size > (uint64_t)SIZE_MAX) {
                        ld_set_error(state, "COPY size overflow in ",
                                     obj->soname);
                        return -1;
                    }
                    size_t copy_sz = (size_t)ref_sym->st_size;
                    if (def_sym && def_sym->st_size < copy_sz) {
                        copy_sz = (size_t)def_sym->st_size;
                    }
                    if (!ldso_obj_range_valid(obj, target_addr, copy_sz,
                                              LDSO_SEG_PROT_W)) {
                        ld_set_error(state, "COPY target out of bounds in ",
                                     obj->soname);
                        return -1;
                    }
                    if (def_obj && !ldso_obj_range_valid(
                            def_obj, (uintptr_t)sym_addr, copy_sz,
                            LDSO_SEG_PROT_R)) {
                        ld_set_error(state, "COPY source out of bounds in ",
                                     obj->soname);
                        return -1;
                    }
                    ld_memcpy((void*)target_addr,
                              (const void*)(uintptr_t)sym_addr, copy_sz);
                }
                break;
            case R_AARCH64_TLS_DTPMOD:
                write_u64(target_addr, def_obj->tls_modid);
                break;
            case R_AARCH64_TLS_DTPREL:
                write_u64(target_addr, tls_sym_val + (uint64_t)r->r_addend);
                break;
            case R_AARCH64_TLS_TPREL:
                if (def_obj->tls_no_static_offset) {
                    ld_set_error(state, "static TLS surplus exhausted: ",
                                 def_obj->soname);
                    return -1;
                }
                write_u64(target_addr,
                          (uint64_t)def_obj->tls_offset + tls_sym_val
                              + (uint64_t)r->r_addend);
                break;
            case R_AARCH64_TLSDESC:
                if (!def_obj->tls_is_dynamic && !def_obj->tls_no_static_offset) {
                    write_u64(target_addr,
                              (uint64_t)(uintptr_t)&__ldso_tlsdesc_static);
                    write_u64(target_addr + sizeof(uint64_t),
                              (uint64_t)def_obj->tls_offset + tls_sym_val
                                  + (uint64_t)r->r_addend);
                } else {
                    LdsoTlsDescArg* desc = ldso_tls_alloc_desc(
                        obj, def_obj->tls_modid,
                        (size_t)(tls_sym_val + (uint64_t)r->r_addend));
                    if (!desc) {
                        ld_set_error(state, "failed to allocate TLSDESC for ",
                                     def_obj->soname);
                        return -1;
                    }
                    write_u64(target_addr,
                              (uint64_t)(uintptr_t)&__ldso_tlsdesc_dynamic);
                    write_u64(target_addr + sizeof(uint64_t),
                              (uint64_t)(uintptr_t)desc);
                }
                break;
            default:
                ld_set_error(state, "unsupported relocation in ", obj->soname);
                return -1;
        }
        if (size_bytes - off < ent_size) break;
        off += ent_size;
    }
    return 0;
}

int ldso_relocate_object(LdsoState* state, LdsoObject* obj,
                         LdsoResolveFn resolve) {
    if (!obj || obj->relocated) return 0;
    int saw_irelative = 0;
    if (apply_rela_table(state, obj, obj->rela, obj->relasz,
                         obj->relaent, resolve, 0, &saw_irelative) < 0) {
        return -1;
    }
    if (apply_rela_table(state, obj, obj->jmprel, obj->pltrelsz,
                         sizeof(LdsoElf64Rela), resolve, 0,
                         &saw_irelative) < 0) {
        return -1;
    }
    if (saw_irelative) {
        if (apply_rela_table(state, obj, obj->rela, obj->relasz,
                             obj->relaent, resolve, 1, NULL) < 0) {
            return -1;
        }
        if (apply_rela_table(state, obj, obj->jmprel, obj->pltrelsz,
                             sizeof(LdsoElf64Rela), resolve, 1, NULL) < 0) {
            return -1;
        }
    }
    obj->relocated = 1;
    return 0;
}
