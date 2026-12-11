#include "ldso_internal.h"

#include <stdio.h>
#include <string.h>

static int fail(const char* msg) {
    printf("ldso_core_test: FAIL: %s\n", msg);
    return 1;
}

static int test_hashes_and_lookup(void) {
    static const char strtab[] = "\0alpha\0beta\0undef_sym\0local_sym";
    static const LdsoElf64Sym syms[] = {
        { .st_name = 0, .st_info = 0, .st_shndx = SHN_UNDEF, .st_value = 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x100 },
        { .st_name = 7, .st_info = (STB_WEAK << 4), .st_shndx = 1, .st_value = 0x200 },
        { .st_name = 12, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF, .st_value = 0x300 },
        { .st_name = 22, .st_info = (STB_LOCAL << 4), .st_shndx = 1, .st_value = 0x400 },
    };

    // Build a 1-bucket SysV hash table covering all 5 symbols.
    uint32_t sysv_hash[2 + 1 + 5] = {
        1, 5,   // nbuckets=1, nchains=5
        1,      // bucket[0] -> 1
        0, 2, 3, 4, 0,
    };

    LdsoObject obj;
    memset(&obj, 0, sizeof(obj));
    obj.load_bias = 0x10000ULL;
    obj.strtab = strtab;
    obj.symtab = syms;
    obj.sysv_hash = sysv_hash;

    uint64_t addr = 0;
    const LdsoElf64Sym* found = NULL;
    if (ldso_lookup_in_object(&obj, "alpha", &addr, &found) != 0
        || addr != 0x10100ULL || found != &syms[1]) {
        return fail("sysv lookup alpha");
    }
    if (ldso_lookup_in_object(&obj, "beta", &addr, &found) != 0
        || addr != 0x10200ULL || found != &syms[2]) {
        return fail("sysv lookup weak beta");
    }
    if (ldso_lookup_in_object(&obj, "undef_sym", &addr, &found) == 0) {
        return fail("sysv lookup should skip SHN_UNDEF");
    }
    if (ldso_lookup_in_object(&obj, "local_sym", &addr, &found) == 0) {
        return fail("sysv lookup should skip STB_LOCAL");
    }

    // Build a 1-bucket GNU hash table for symoffset=1 (syms 1..4).
    uint32_t h_alpha = ldso_gnu_hash("alpha");
    uint32_t h_beta = ldso_gnu_hash("beta");
    uint32_t h_undef = ldso_gnu_hash("undef_sym");
    uint32_t h_local = ldso_gnu_hash("local_sym");
    struct {
        uint32_t nbuckets;
        uint32_t symoffset;
        uint32_t bloom_size;
        uint32_t bloom_shift;
        uint64_t bloom[1];
        uint32_t buckets[1];
        uint32_t chains[4];
    } gnu_hash = {
        .nbuckets = 1,
        .symoffset = 1,
        .bloom_size = 1,
        .bloom_shift = 6,
        .bloom = { ~0ULL },
        .buckets = { 1 },
        .chains = {
            h_alpha & ~1U,
            h_beta & ~1U,
            h_undef & ~1U,
            h_local | 1U,
        },
    };
    obj.sysv_hash = NULL;
    obj.gnu_hash = (const uint32_t*)&gnu_hash;

    if (ldso_lookup_in_object(&obj, "alpha", &addr, &found) != 0
        || addr != 0x10100ULL) {
        return fail("gnu lookup alpha");
    }
    if (ldso_lookup_in_object(&obj, "beta", &addr, &found) != 0
        || addr != 0x10200ULL) {
        return fail("gnu lookup beta");
    }
    if (ldso_lookup_in_object(&obj, "undef_sym", &addr, &found) == 0
        || ldso_lookup_in_object(&obj, "missing", &addr, &found) == 0) {
        return fail("gnu lookup should reject undef/missing");
    }
    return 0;
}

static uint64_t g_mock_target_value = 0xCAFEBABE12345678ULL;
static LdsoElf64Sym g_mock_target_sym = {
    .st_info = (STB_GLOBAL << 4),
    .st_shndx = 1,
    .st_size = sizeof(uint64_t),
};

static LdsoObject g_mock_tls_obj = {
    .used = 1,
    .has_tls = 1,
    .tls_modid = 2,
    .tls_offset = 64,
};

static LdsoElf64Sym g_mock_tls_sym = {
    .st_info = (STB_GLOBAL << 4) | STT_TLS,
    .st_shndx = 1,
    .st_value = 0x18,
    .st_size = 4,
};

void __ldso_tlsdesc_static(void) {}

static int mock_resolve(LdsoState* state, const LdsoObject* requester,
                        const char* name, int skip_copy_main,
                        uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                        const LdsoObject** def_obj_out) {
    (void)state;
    (void)requester;
    (void)skip_copy_main;
    if (strcmp(name, "ext_fn") == 0) {
        *addr_out = 0x44556677ULL;
        if (sym_out) *sym_out = &g_mock_target_sym;
        if (def_obj_out) *def_obj_out = NULL;
        return 0;
    }
    if (strcmp(name, "ext_var") == 0) {
        *addr_out = (uint64_t)(uintptr_t)&g_mock_target_value;
        if (sym_out) *sym_out = &g_mock_target_sym;
        if (def_obj_out) *def_obj_out = NULL;
        return 0;
    }
    if (strcmp(name, "ext_tls") == 0) {
        *addr_out = 0xDEADBEEF00000018ULL;
        if (sym_out) *sym_out = &g_mock_tls_sym;
        if (def_obj_out) *def_obj_out = &g_mock_tls_obj;
        return 0;
    }
    return -1;
}

static int test_relocations_and_dynamic(void) {
    static const char strtab[] =
        "\0libfoo.so.1\0libdep.so\0/opt/lib\0ext_fn\0ext_var\0weak_undef\0missing_strong";
    static const LdsoElf64Sym syms[] = {
        { 0 },
        { .st_name = 32, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF },
        { .st_name = 39, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF, .st_size = 8 },
        { .st_name = 47, .st_info = (STB_WEAK << 4), .st_shndx = SHN_UNDEF },
        { .st_name = 58, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF },
    };

    uint64_t slots[6] = { 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666 };
    LdsoElf64Rela rela[5] = {
        { .r_offset = (uint64_t)(uintptr_t)&slots[0], .r_info = R_AARCH64_RELATIVE, .r_addend = 0x40 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[1], .r_info = ((uint64_t)1 << 32) | R_AARCH64_ABS64, .r_addend = 8 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[2], .r_info = ((uint64_t)1 << 32) | R_AARCH64_GLOB_DAT, .r_addend = 0 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[3], .r_info = ((uint64_t)2 << 32) | R_AARCH64_COPY, .r_addend = 0 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[4], .r_info = ((uint64_t)3 << 32) | R_AARCH64_GLOB_DAT, .r_addend = 0 },
    };
    LdsoElf64Rela jmprel[1] = {
        { .r_offset = (uint64_t)(uintptr_t)&slots[5], .r_info = ((uint64_t)1 << 32) | R_AARCH64_JUMP_SLOT, .r_addend = 0 },
    };

    LdsoElf64Dyn dyn[] = {
        { .d_tag = DT_STRTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)strtab },
        { .d_tag = DT_STRSZ, .d_un.d_val = sizeof(strtab) },
        { .d_tag = DT_SYMTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)syms },
        { .d_tag = DT_SONAME, .d_un.d_val = 1 },
        { .d_tag = DT_NEEDED, .d_un.d_val = 13 },
        { .d_tag = DT_RUNPATH, .d_un.d_val = 23 },
        { .d_tag = DT_RELA, .d_un.d_ptr = (uint64_t)(uintptr_t)rela },
        { .d_tag = DT_RELASZ, .d_un.d_val = sizeof(rela) },
        { .d_tag = DT_JMPREL, .d_un.d_ptr = (uint64_t)(uintptr_t)jmprel },
        { .d_tag = DT_PLTRELSZ, .d_un.d_val = sizeof(jmprel) },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };

    LdsoElf64Phdr phdrs[2] = {
        { .p_type = PT_DYNAMIC, .p_vaddr = (uint64_t)(uintptr_t)dyn },
        { .p_type = PT_GNU_RELRO, .p_vaddr = 0x3000, .p_memsz = 0x1000 },
    };

    LdsoState state;
    memset(&state, 0, sizeof(state));
    LdsoObject* obj = &state.objects[0];
    obj->used = 1;
    obj->load_bias = 0;
    if (ldso_parse_phdrs(obj, 0, phdrs, 2) < 0) return fail("parse_phdrs");
    if (strcmp(obj->soname, "libfoo.so.1") != 0
        || obj->needed_count != 1
        || strcmp(obj->needed[0], "libdep.so") != 0
        || strcmp(obj->runpath, "/opt/lib") != 0
        || obj->relro_start != 0x3000 || obj->relro_size != 0x1000) {
        return fail("dynamic metadata mismatch");
    }

    if (ldso_relocate_object(&state, obj, mock_resolve) < 0) {
        return fail("relocate_object failed");
    }
    if (slots[0] != 0x40ULL || slots[1] != 0x4455667FULL
        || slots[2] != 0x44556677ULL || slots[3] != g_mock_target_value
        || slots[4] != 0ULL || slots[5] != 0x44556677ULL) {
        return fail("relocated slot values mismatch");
    }

    // Verify missing strong symbol fails cleanly.
    LdsoElf64Rela bad_rela = {
        .r_offset = (uint64_t)(uintptr_t)&slots[0],
        .r_info = ((uint64_t)4 << 32) | R_AARCH64_GLOB_DAT,
    };
    obj->relocated = 0;
    obj->rela = &bad_rela;
    obj->relasz = sizeof(bad_rela);
    obj->jmprel = NULL;
    obj->pltrelsz = 0;
    if (ldso_relocate_object(&state, obj, mock_resolve) == 0
        || !state.dlerror_pending) {
        return fail("missing strong symbol should fail");
    }
    return 0;
}

static int test_tls_phdr_and_relocs(void) {
    static const char strtab[] = "\0ext_tls";
    static const LdsoElf64Sym syms[] = {
        { 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4) | STT_TLS, .st_shndx = SHN_UNDEF },
    };
    uint64_t slots[5] = { 0 };
    LdsoElf64Rela rela[4] = {
        { .r_offset = (uint64_t)(uintptr_t)&slots[0], .r_info = ((uint64_t)1 << 32) | R_AARCH64_TLS_TPREL, .r_addend = 4 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[1], .r_info = ((uint64_t)1 << 32) | R_AARCH64_TLS_DTPMOD, .r_addend = 0 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[2], .r_info = ((uint64_t)1 << 32) | R_AARCH64_TLS_DTPREL, .r_addend = 8 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[3], .r_info = ((uint64_t)1 << 32) | R_AARCH64_TLSDESC, .r_addend = 4 },
    };
    LdsoElf64Dyn dyn[] = {
        { .d_tag = DT_STRTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)strtab },
        { .d_tag = DT_STRSZ, .d_un.d_val = sizeof(strtab) },
        { .d_tag = DT_SYMTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)syms },
        { .d_tag = DT_RELA, .d_un.d_ptr = (uint64_t)(uintptr_t)rela },
        { .d_tag = DT_RELASZ, .d_un.d_val = sizeof(rela) },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };
    uint8_t tls_template[16] = { 1, 2, 3, 4 };
    LdsoElf64Phdr phdrs[2] = {
        { .p_type = PT_DYNAMIC, .p_vaddr = (uint64_t)(uintptr_t)dyn },
        {
            .p_type = PT_TLS,
            .p_vaddr = (uint64_t)(uintptr_t)tls_template,
            .p_filesz = 16,
            .p_memsz = 32,
            .p_align = 16,
        },
    };

    LdsoState state;
    memset(&state, 0, sizeof(state));
    LdsoObject* obj = &state.objects[0];
    obj->used = 1;
    if (ldso_parse_phdrs(obj, 0, phdrs, 2) < 0) return fail("tls parse_phdrs");
    if (!obj->has_tls || obj->tls_init_image != (uintptr_t)tls_template
        || obj->tls_filesz != 16 || obj->tls_memsz != 32 || obj->tls_align != 16) {
        return fail("PT_TLS metadata mismatch");
    }
    if (ldso_relocate_object(&state, obj, mock_resolve) < 0) {
        return fail("tls relocate_object failed");
    }
    // Verify STT_TLS uses st_value (0x18), NOT load_bias + st_value (0xDEADBEEF00000018).
    if (slots[0] != 64ULL + 0x18ULL + 4ULL
        || slots[1] != 2ULL
        || slots[2] != 0x18ULL + 8ULL
        || slots[3] != (uint64_t)(uintptr_t)&__ldso_tlsdesc_static
        || slots[4] != 64ULL + 0x18ULL + 4ULL) {
        return fail("TLS relocation values mismatch");
    }
    return 0;
}

static int test_hashed_lookup_reuse(void) {
    static const char strtab[] = "\0gamma\0delta";
    static const LdsoElf64Sym syms[] = {
        { 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x100 },
        { .st_name = 7, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x200 },
    };

    uint32_t gnu_hash_tab[8] = { 1, 1, 1, 6, 0, 0, 1, 0 };
    *(uint64_t*)(void*)&gnu_hash_tab[4] = ~0ULL;
    gnu_hash_tab[7] = ldso_gnu_hash("gamma") | 1U;

    uint32_t sysv_hash_tab[2 + 1 + 3] = {
        1, 3,
        1,
        0, 2, 0,
    };

    LdsoObject gnu_obj;
    memset(&gnu_obj, 0, sizeof(gnu_obj));
    gnu_obj.load_bias = 0x10000ULL;
    gnu_obj.strtab = strtab;
    gnu_obj.symtab = syms;
    gnu_obj.gnu_hash = gnu_hash_tab;

    LdsoObject sysv_obj;
    memset(&sysv_obj, 0, sizeof(sysv_obj));
    sysv_obj.load_bias = 0x20000ULL;
    sysv_obj.strtab = strtab;
    sysv_obj.symtab = syms;
    sysv_obj.sysv_hash = sysv_hash_tab;

    uint32_t gh = ldso_gnu_hash("delta");
    int sysv_ready = 0;
    uint32_t sh = 0;
    uint64_t addr = 0;
    const LdsoElf64Sym* sym = NULL;

    if (ldso_lookup_in_object_hashed(&gnu_obj, "delta", gh, &sysv_ready, &sh,
                                     &addr, &sym) == 0) {
        return fail("hashed lookup delta miss in gnu_obj");
    }
    if (sysv_ready != 0) return fail("gnu lookup should not precompute sysv");
    if (ldso_lookup_in_object_hashed(&sysv_obj, "delta", gh, &sysv_ready, &sh,
                                     &addr, &sym) != 0
        || addr != 0x20200ULL || sysv_ready != 1
        || sh != ldso_sysv_hash("delta")) {
        return fail("hashed lookup delta hit in sysv_obj");
    }
    if (ldso_lookup_in_object_hashed(&gnu_obj, "gamma", ldso_gnu_hash("gamma"),
                                     &sysv_ready, &sh, &addr, &sym) != 0
        || addr != 0x10100ULL) {
        return fail("hashed lookup gamma hit in gnu_obj");
    }
    return 0;
}

int main(void) {
    if (test_hashes_and_lookup() != 0) return 1;
    if (test_relocations_and_dynamic() != 0) return 1;
    if (test_tls_phdr_and_relocs() != 0) return 1;
    if (test_hashed_lookup_reuse() != 0) return 1;
    puts("ldso_core_test: PASS");
    return 0;
}
