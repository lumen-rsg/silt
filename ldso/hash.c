#include "ldso_internal.h"

uint32_t ldso_gnu_hash(const char* name) {
    uint32_t h = 5381U;
    for (const unsigned char* s = (const unsigned char*)name; *s; s++) {
        h = (h << 5) + h + *s;
    }
    return h;
}

uint32_t ldso_sysv_hash(const char* name) {
    uint32_t h = 0;
    for (const unsigned char* s = (const unsigned char*)name; *s; s++) {
        h = (h << 4) + *s;
        uint32_t g = h & 0xF0000000U;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

int ldso_get_sym_version(const LdsoObject* obj, uint32_t sym_idx,
                         LdsoSymVersion* ver_out) {
    if (!ver_out) return 0;
    ver_out->name = NULL;
    ver_out->hash = 0;
    ver_out->hidden = 0;

    if (!obj || !obj->versym || !obj->strtab || obj->strsz == 0U
        || (size_t)sym_idx >= obj->sym_count) {
        return 0;
    }
    uint16_t raw = obj->versym[sym_idx];
    uint16_t ver_idx = raw & VER_NDX_MASK;
    if (ver_idx < 2U) return 0;

    if (obj->verneed && obj->verneed_num > 0U) {
        uintptr_t cur = (uintptr_t)obj->verneed;
        for (size_t i = 0; i < obj->verneed_num; i++) {
            LdsoElf64Verneed vn;
            __builtin_memcpy(&vn, (const void*)cur, sizeof(vn));
            if (vn.vn_cnt > 0U && vn.vn_aux > 0U) {
                uintptr_t aux_cur = cur + (uintptr_t)vn.vn_aux;
                for (uint16_t j = 0; j < vn.vn_cnt; j++) {
                    LdsoElf64Vernaux vna;
                    __builtin_memcpy(&vna, (const void*)aux_cur, sizeof(vna));
                    if ((vna.vna_other & VER_NDX_MASK) == ver_idx
                        && (size_t)vna.vna_name < obj->strsz) {
                        ver_out->name = obj->strtab + vna.vna_name;
                        ver_out->hash = vna.vna_hash;
                        ver_out->hidden = (raw & VER_NDX_HIDDEN) ? 1U : 0U;
                        return 1;
                    }
                    if ((uint16_t)(j + 1U) < vn.vn_cnt) {
                        if (vna.vna_next == 0U) break;
                        aux_cur += (uintptr_t)vna.vna_next;
                    }
                }
            }
            if (i + 1U < obj->verneed_num) {
                if (vn.vn_next == 0U) break;
                cur += (uintptr_t)vn.vn_next;
            }
        }
    }

    if (obj->verdef && obj->verdef_num > 0U) {
        uintptr_t cur = (uintptr_t)obj->verdef;
        for (size_t i = 0; i < obj->verdef_num; i++) {
            LdsoElf64Verdef vd;
            __builtin_memcpy(&vd, (const void*)cur, sizeof(vd));
            if ((vd.vd_ndx & VER_NDX_MASK) == ver_idx
                && vd.vd_cnt > 0U && vd.vd_aux > 0U) {
                LdsoElf64Verdaux vda;
                __builtin_memcpy(&vda, (const void*)(cur + (uintptr_t)vd.vd_aux),
                                 sizeof(vda));
                if ((size_t)vda.vda_name < obj->strsz) {
                    ver_out->name = obj->strtab + vda.vda_name;
                    ver_out->hash = vd.vd_hash;
                    ver_out->hidden = (raw & VER_NDX_HIDDEN) ? 1U : 0U;
                    return 1;
                }
            }
            if (i + 1U < obj->verdef_num) {
                if (vd.vd_next == 0U) break;
                cur += (uintptr_t)vd.vd_next;
            }
        }
    }

    return 0;
}

static int sym_version_matches(const LdsoObject* obj, uint32_t sym_idx,
                               const LdsoSymVersion* req_ver) {
    // Unversioned defining objects satisfy both versioned and unversioned
    // lookups per ELF gABI.
    if (!obj->versym || (size_t)sym_idx >= obj->sym_count) {
        return 1;
    }

    uint16_t def_raw = obj->versym[sym_idx];
    uint16_t def_idx = def_raw & VER_NDX_MASK;
    int def_hidden = (def_raw & VER_NDX_HIDDEN) != 0U;

    if (def_idx == VER_NDX_LOCAL) return 0;

    if (!req_ver || !req_ver->name) {
        // Unversioned lookup: match global version 1 or default (non-hidden)
        // versioned definitions; exclude hidden (0x8000) versions.
        if (def_idx == VER_NDX_GLOBAL) return 1;
        return !def_hidden;
    }

    // Versioned lookup: if the defining object has no DT_VERDEF table,
    // an unversioned global definition (VER_NDX_GLOBAL) still satisfies it.
    if (!obj->verdef || obj->verdef_num == 0U) {
        return def_idx == VER_NDX_GLOBAL;
    }

    // Match def_idx against DT_VERDEF (ignoring the 0x8000 hidden bit so
    // explicit version requests bind to hidden legacy versions).
    uintptr_t cur = (uintptr_t)obj->verdef;
    for (size_t i = 0; i < obj->verdef_num; i++) {
        LdsoElf64Verdef vd;
        __builtin_memcpy(&vd, (const void*)cur, sizeof(vd));
        if ((vd.vd_ndx & VER_NDX_MASK) == def_idx
            && vd.vd_cnt > 0U && vd.vd_aux > 0U) {
            if (req_ver->hash != 0U && vd.vd_hash != req_ver->hash) {
                return 0;
            }
            LdsoElf64Verdaux vda;
            __builtin_memcpy(&vda, (const void*)(cur + (uintptr_t)vd.vd_aux),
                             sizeof(vda));
            if ((size_t)vda.vda_name < obj->strsz
                && ld_strcmp(obj->strtab + vda.vda_name, req_ver->name) == 0) {
                return 1;
            }
            return 0;
        }
        if (i + 1U < obj->verdef_num) {
            if (vd.vd_next == 0U) break;
            cur += (uintptr_t)vd.vd_next;
        }
    }
    return 0;
}

static int sym_matches(const LdsoObject* obj, uint32_t sym_idx,
                       const LdsoElf64Sym* sym, const char* name,
                       const LdsoSymVersion* ver) {
    if (sym->st_shndx == SHN_UNDEF) return 0;
    uint8_t bind = ELF64_ST_BIND(sym->st_info);
    if (bind != STB_GLOBAL && bind != STB_WEAK) return 0;
    if (obj->strsz == 0U || (size_t)sym->st_name >= obj->strsz) return 0;
    if (ld_strcmp(obj->strtab + sym->st_name, name) != 0) return 0;
    return sym_version_matches(obj, sym_idx, ver);
}

static int lookup_gnu_hash(const LdsoObject* obj, const char* name,
                           const LdsoSymVersion* ver, uint32_t hash,
                           uint64_t* addr_out, const LdsoElf64Sym** sym_out) {
    const uint32_t* h = obj->gnu_hash;
    uint32_t nbuckets = h[0];
    uint32_t symoffset = h[1];
    uint32_t bloom_size = h[2];
    uint32_t bloom_shift = h[3];
    if (nbuckets == 0U || bloom_size == 0U || bloom_shift >= 32U) return -1;
    if (obj->sym_count == 0U || (size_t)symoffset >= obj->sym_count) return -1;

    const uint64_t* bloom = (const uint64_t*)(const void*)(h + 4);
    const uint32_t* buckets = (const uint32_t*)(const void*)(bloom + bloom_size);
    const uint32_t* chains = buckets + nbuckets;

    uint32_t bloom_idx = ((bloom_size & (bloom_size - 1U)) == 0U)
        ? ((hash >> 6) & (bloom_size - 1U))
        : ((hash >> 6) % bloom_size);
    uint64_t word = bloom[bloom_idx];
    uint64_t mask = (1ULL << (hash & 63U))
        | (1ULL << ((hash >> bloom_shift) & 63U));
    if ((word & mask) != mask) return -1;

    uint32_t idx = buckets[hash % nbuckets];
    if (idx < symoffset || (size_t)idx >= obj->sym_count) return -1;

    size_t max_steps = obj->sym_count - (size_t)idx;
    for (size_t step = 0; step < max_steps; step++, idx++) {
        const LdsoElf64Sym* sym = &obj->symtab[idx];
        uint32_t chain_hash = chains[idx - symoffset];
        if (((chain_hash ^ hash) & ~1U) == 0
            && sym_matches(obj, idx, sym, name, ver)) {
            if (addr_out) *addr_out = obj->load_bias + sym->st_value;
            if (sym_out) *sym_out = sym;
            return 0;
        }
        if (chain_hash & 1U) break;
    }
    return -1;
}

static int lookup_sysv_hash(const LdsoObject* obj, const char* name,
                            const LdsoSymVersion* ver, uint32_t hash,
                            uint64_t* addr_out, const LdsoElf64Sym** sym_out) {
    const uint32_t* h = obj->sysv_hash;
    uint32_t nbuckets = h[0];
    uint32_t nchains = h[1];
    if (nbuckets == 0U || nchains == 0U || obj->sym_count == 0U) return -1;

    size_t sym_limit = obj->sym_count < (size_t)nchains
        ? obj->sym_count : (size_t)nchains;
    const uint32_t* buckets = h + 2;
    const uint32_t* chains = buckets + nbuckets;
    uint32_t steps = 0;
    for (uint32_t idx = buckets[hash % nbuckets];
         idx != 0U && (size_t)idx < sym_limit && steps < nchains;
         idx = chains[idx], steps++) {
        const LdsoElf64Sym* sym = &obj->symtab[idx];
        if (sym_matches(obj, idx, sym, name, ver)) {
            if (addr_out) *addr_out = obj->load_bias + sym->st_value;
            if (sym_out) *sym_out = sym;
            return 0;
        }
    }
    return -1;
}

int ldso_lookup_in_object_hashed_ver(const LdsoObject* obj, const char* name,
                                     const LdsoSymVersion* ver,
                                     uint32_t gnu_hash,
                                     int* sysv_ready, uint32_t* sysv_hash,
                                     uint64_t* addr_out,
                                     const LdsoElf64Sym** sym_out) {
    if (!obj || !obj->symtab || !obj->strtab || obj->strsz == 0U || !name) {
        return -1;
    }
    if (obj->gnu_hash) {
        return lookup_gnu_hash(obj, name, ver, gnu_hash, addr_out, sym_out);
    }
    if (obj->sysv_hash) {
        if (!*sysv_ready) {
            *sysv_hash = ldso_sysv_hash(name);
            *sysv_ready = 1;
        }
        return lookup_sysv_hash(obj, name, ver, *sysv_hash, addr_out, sym_out);
    }
    return -1;
}

int ldso_lookup_in_object_hashed(const LdsoObject* obj, const char* name,
                                 uint32_t gnu_hash,
                                 int* sysv_ready, uint32_t* sysv_hash,
                                 uint64_t* addr_out,
                                 const LdsoElf64Sym** sym_out) {
    return ldso_lookup_in_object_hashed_ver(
        obj, name, NULL, gnu_hash, sysv_ready, sysv_hash, addr_out, sym_out);
}

int ldso_lookup_in_object_versioned(const LdsoObject* obj, const char* name,
                                    const LdsoSymVersion* ver,
                                    uint64_t* addr_out,
                                    const LdsoElf64Sym** sym_out) {
    if (!obj || !obj->symtab || !obj->strtab || obj->strsz == 0U || !name) {
        return -1;
    }
    if (obj->gnu_hash) {
        return lookup_gnu_hash(
            obj, name, ver, ldso_gnu_hash(name), addr_out, sym_out);
    }
    if (obj->sysv_hash) {
        return lookup_sysv_hash(
            obj, name, ver, ldso_sysv_hash(name), addr_out, sym_out);
    }
    return -1;
}

int ldso_lookup_in_object(const LdsoObject* obj, const char* name,
                          uint64_t* addr_out, const LdsoElf64Sym** sym_out) {
    return ldso_lookup_in_object_versioned(obj, name, NULL, addr_out, sym_out);
}
