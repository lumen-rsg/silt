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

static int sym_matches(const LdsoObject* obj, const LdsoElf64Sym* sym,
                       const char* name) {
    if (sym->st_shndx == SHN_UNDEF) return 0;
    uint8_t bind = ELF64_ST_BIND(sym->st_info);
    if (bind != STB_GLOBAL && bind != STB_WEAK) return 0;
    return ld_strcmp(obj->strtab + sym->st_name, name) == 0;
}

static int lookup_gnu_hash(const LdsoObject* obj, const char* name,
                           uint32_t hash,
                           uint64_t* addr_out, const LdsoElf64Sym** sym_out) {
    const uint32_t* h = obj->gnu_hash;
    uint32_t nbuckets = h[0];
    uint32_t symoffset = h[1];
    uint32_t bloom_size = h[2];
    uint32_t bloom_shift = h[3];
    if (nbuckets == 0 || bloom_size == 0) return -1;

    const uint64_t* bloom = (const uint64_t*)(const void*)(h + 4);
    const uint32_t* buckets = (const uint32_t*)(const void*)(bloom + bloom_size);
    const uint32_t* chains = buckets + nbuckets;

    uint64_t word = bloom[(hash / 64U) % bloom_size];
    uint64_t mask = (1ULL << (hash % 64U))
        | (1ULL << ((hash >> bloom_shift) % 64U));
    if ((word & mask) != mask) return -1;

    uint32_t idx = buckets[hash % nbuckets];
    if (idx < symoffset) return -1;

    for (;;) {
        const LdsoElf64Sym* sym = &obj->symtab[idx];
        uint32_t chain_hash = chains[idx - symoffset];
        if (((chain_hash ^ hash) & ~1U) == 0 && sym_matches(obj, sym, name)) {
            if (addr_out) *addr_out = obj->load_bias + sym->st_value;
            if (sym_out) *sym_out = sym;
            return 0;
        }
        if (chain_hash & 1U) break;
        idx++;
    }
    return -1;
}

static int lookup_sysv_hash(const LdsoObject* obj, const char* name,
                            uint32_t hash,
                            uint64_t* addr_out, const LdsoElf64Sym** sym_out) {
    const uint32_t* h = obj->sysv_hash;
    uint32_t nbuckets = h[0];
    uint32_t nchains = h[1];
    if (nbuckets == 0 || nchains == 0) return -1;

    const uint32_t* buckets = h + 2;
    const uint32_t* chains = buckets + nbuckets;
    for (uint32_t idx = buckets[hash % nbuckets];
         idx != 0 && idx < nchains; idx = chains[idx]) {
        const LdsoElf64Sym* sym = &obj->symtab[idx];
        if (sym_matches(obj, sym, name)) {
            if (addr_out) *addr_out = obj->load_bias + sym->st_value;
            if (sym_out) *sym_out = sym;
            return 0;
        }
    }
    return -1;
}

int ldso_lookup_in_object_hashed(const LdsoObject* obj, const char* name,
                                 uint32_t gnu_hash,
                                 int* sysv_ready, uint32_t* sysv_hash,
                                 uint64_t* addr_out,
                                 const LdsoElf64Sym** sym_out) {
    if (!obj || !obj->symtab || !obj->strtab || !name) return -1;
    if (obj->gnu_hash) {
        return lookup_gnu_hash(obj, name, gnu_hash, addr_out, sym_out);
    }
    if (obj->sysv_hash) {
        if (!*sysv_ready) {
            *sysv_hash = ldso_sysv_hash(name);
            *sysv_ready = 1;
        }
        return lookup_sysv_hash(obj, name, *sysv_hash, addr_out, sym_out);
    }
    return -1;
}

int ldso_lookup_in_object(const LdsoObject* obj, const char* name,
                          uint64_t* addr_out, const LdsoElf64Sym** sym_out) {
    if (!obj || !obj->symtab || !obj->strtab || !name) return -1;
    if (obj->gnu_hash) {
        return lookup_gnu_hash(
            obj, name, ldso_gnu_hash(name), addr_out, sym_out);
    }
    if (obj->sysv_hash) {
        return lookup_sysv_hash(
            obj, name, ldso_sysv_hash(name), addr_out, sym_out);
    }
    return -1;
}
