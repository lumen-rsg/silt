#include "ldso_internal.h"

void ldso_self_relocate(uintptr_t base, const LdsoElf64Dyn* dyn) {
    if (!dyn) return;
    uintptr_t rela_addr = 0;
    size_t relasz = 0;
    size_t relaent = sizeof(LdsoElf64Rela);
    for (const LdsoElf64Dyn* d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_RELA) rela_addr = base + (uintptr_t)d->d_un.d_ptr;
        else if (d->d_tag == DT_RELASZ) relasz = (size_t)d->d_un.d_val;
        else if (d->d_tag == DT_RELAENT && d->d_un.d_val != 0) {
            relaent = (size_t)d->d_un.d_val;
        }
    }
    if (!rela_addr || !relasz) return;
    for (size_t off = 0; off + sizeof(LdsoElf64Rela) <= relasz; off += relaent) {
        const LdsoElf64Rela* r = (const LdsoElf64Rela*)(rela_addr + off);
        if (ELF64_R_TYPE(r->r_info) == R_AARCH64_RELATIVE) {
            uint64_t* target = (uint64_t*)(base + (uintptr_t)r->r_offset);
            *target = (uint64_t)(base + (int64_t)r->r_addend);
        }
    }
}

static int apply_rela_table(LdsoState* state, LdsoObject* obj,
                            const LdsoElf64Rela* table, size_t size_bytes,
                            size_t ent_size, LdsoResolveFn resolve) {
    if (!table || !size_bytes) return 0;
    if (ent_size < sizeof(LdsoElf64Rela)) ent_size = sizeof(LdsoElf64Rela);
    uintptr_t load_bias = obj->load_bias;
    for (size_t off = 0; off + sizeof(LdsoElf64Rela) <= size_bytes;
         off += ent_size) {
        const LdsoElf64Rela* r =
            (const LdsoElf64Rela*)((const uint8_t*)table + off);
        if (r->r_info == R_AARCH64_RELATIVE) {
            *(uint64_t*)(load_bias + (uintptr_t)r->r_offset) =
                (uint64_t)((int64_t)load_bias + r->r_addend);
            continue;
        }
        uint32_t type = ELF64_R_TYPE(r->r_info);
        uint32_t sym_idx = ELF64_R_SYM(r->r_info);
        uint64_t* target = (uint64_t*)(load_bias + (uintptr_t)r->r_offset);

        if (type == R_AARCH64_NONE) continue;
        if (type == R_AARCH64_RELATIVE) {
            *target = (uint64_t)((int64_t)load_bias + r->r_addend);
            continue;
        }

        if (!obj->symtab || !obj->strtab) {
            ld_set_error(state, "missing symtab/strtab in ", obj->soname);
            return -1;
        }
        const LdsoElf64Sym* ref_sym = &obj->symtab[sym_idx];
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
            if (resolve(state, obj, sym_name, skip_main,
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

        switch (type) {
            case R_AARCH64_ABS64:
                *target = (uint64_t)((int64_t)sym_addr + r->r_addend);
                break;
            case R_AARCH64_GLOB_DAT:
            case R_AARCH64_JUMP_SLOT:
                *target = sym_addr;
                break;
            case R_AARCH64_COPY:
                if (sym_addr != 0 && ref_sym->st_size > 0) {
                    size_t copy_sz = (size_t)ref_sym->st_size;
                    if (def_sym && def_sym->st_size < copy_sz) {
                        copy_sz = (size_t)def_sym->st_size;
                    }
                    ld_memcpy(target, (const void*)(uintptr_t)sym_addr, copy_sz);
                }
                break;
            case R_AARCH64_TLS_DTPMOD:
                *target = def_obj->tls_modid;
                break;
            case R_AARCH64_TLS_DTPREL:
                *target = (uint64_t)((int64_t)tls_sym_val + r->r_addend);
                break;
            case R_AARCH64_TLS_TPREL:
                *target = (uint64_t)((int64_t)def_obj->tls_offset
                                     + (int64_t)tls_sym_val + r->r_addend);
                break;
            case R_AARCH64_TLSDESC:
                target[0] = (uint64_t)(uintptr_t)&__ldso_tlsdesc_static;
                target[1] = (uint64_t)((int64_t)def_obj->tls_offset
                                        + (int64_t)tls_sym_val + r->r_addend);
                break;
            default:
                ld_set_error(state, "unsupported relocation in ", obj->soname);
                return -1;
        }
    }
    return 0;
}

int ldso_relocate_object(LdsoState* state, LdsoObject* obj,
                         LdsoResolveFn resolve) {
    if (!obj || obj->relocated) return 0;
    if (apply_rela_table(state, obj, obj->rela, obj->relasz,
                         obj->relaent, resolve) < 0) {
        return -1;
    }
    if (apply_rela_table(state, obj, obj->jmprel, obj->pltrelsz,
                         sizeof(LdsoElf64Rela), resolve) < 0) {
        return -1;
    }
    obj->relocated = 1;
    return 0;
}
