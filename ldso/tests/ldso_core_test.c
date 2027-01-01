#include "ldso_internal.h"

#include <stdio.h>
#include <string.h>

static int fail(const char* msg) {
    printf("ldso_core_test: FAIL: %s\n", msg);
    return 1;
}

static void add_seg(LdsoObject* obj, const void* ptr, size_t len,
                    uint32_t prot) {
    if (obj->segment_count < LDSO_MAX_SEGMENTS) {
        obj->segments[obj->segment_count++] = (LdsoSegment){
            .start = (uintptr_t)ptr,
            .len = len,
            .prot = prot,
        };
    }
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
    obj.strsz = sizeof(strtab);
    obj.symtab = syms;
    obj.sym_count = 5U;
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
void __ldso_tlsdesc_dynamic(void) {}

static uintptr_t mock_ifunc_resolver(uint64_t hwcap) {
    (void)hwcap;
    return 0x1122334455667788ULL;
}

static void mock_init_fn(void) {}
static void mock_fini_fn(void) {}

static int mock_resolve(LdsoState* state, const LdsoObject* requester,
                        const char* name, const LdsoSymVersion* ver,
                        int skip_copy_main,
                        uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                        const LdsoObject** def_obj_out) {
    (void)state;
    (void)requester;
    (void)ver;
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
        "\0libfoo.so.1\0libdep.so\0/opt/lib\0ext_fn\0ext_var\0weak_undef\0missing_strong\0/old/rpath";
    static const LdsoElf64Sym syms[] = {
        { 0 },
        { .st_name = 32, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF },
        { .st_name = 39, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF, .st_size = 8 },
        { .st_name = 47, .st_info = (STB_WEAK << 4), .st_shndx = SHN_UNDEF },
        { .st_name = 58, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF },
    };

    uint64_t slots[7] = { 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666, 0 };
    uint8_t relro_buf[64] = { 0 };
    LdsoElf64Rela rela[6] = {
        { .r_offset = (uint64_t)(uintptr_t)&slots[0], .r_info = R_AARCH64_RELATIVE, .r_addend = 0x40 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[1], .r_info = ((uint64_t)1 << 32) | R_AARCH64_ABS64, .r_addend = 8 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[2], .r_info = ((uint64_t)1 << 32) | R_AARCH64_GLOB_DAT, .r_addend = 0 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[3], .r_info = ((uint64_t)2 << 32) | R_AARCH64_COPY, .r_addend = 0 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[4], .r_info = ((uint64_t)3 << 32) | R_AARCH64_GLOB_DAT, .r_addend = 0 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[6], .r_info = R_AARCH64_IRELATIVE, .r_addend = (int64_t)(uintptr_t)mock_ifunc_resolver },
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
        { .d_tag = DT_RPATH, .d_un.d_val = 73 },
        { .d_tag = DT_INIT, .d_un.d_ptr = (uint64_t)(uintptr_t)mock_init_fn },
        { .d_tag = DT_FINI, .d_un.d_ptr = (uint64_t)(uintptr_t)mock_fini_fn },
        { .d_tag = DT_RELA, .d_un.d_ptr = (uint64_t)(uintptr_t)rela },
        { .d_tag = DT_RELASZ, .d_un.d_val = sizeof(rela) },
        { .d_tag = DT_JMPREL, .d_un.d_ptr = (uint64_t)(uintptr_t)jmprel },
        { .d_tag = DT_PLTRELSZ, .d_un.d_val = sizeof(jmprel) },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };

    LdsoElf64Phdr phdrs[2] = {
        { .p_type = PT_DYNAMIC, .p_vaddr = (uint64_t)(uintptr_t)dyn, .p_memsz = sizeof(dyn) },
        { .p_type = PT_GNU_RELRO, .p_vaddr = (uint64_t)(uintptr_t)relro_buf, .p_memsz = sizeof(relro_buf) },
    };

    LdsoState state;
    memset(&state, 0, sizeof(state));
    LdsoObject* obj = &state.objects[0];
    obj->used = 1;
    obj->load_bias = 0;
    add_seg(obj, strtab, sizeof(strtab), LDSO_SEG_PROT_R);
    add_seg(obj, syms, sizeof(syms), LDSO_SEG_PROT_R);
    add_seg(obj, rela, sizeof(rela), LDSO_SEG_PROT_R);
    add_seg(obj, jmprel, sizeof(jmprel), LDSO_SEG_PROT_R);
    add_seg(obj, dyn, sizeof(dyn), LDSO_SEG_PROT_R);
    add_seg(obj, relro_buf, sizeof(relro_buf), LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);
    add_seg(obj, slots, sizeof(slots), LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);
    add_seg(obj, (const void*)(uintptr_t)mock_ifunc_resolver, 64U,
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);
    add_seg(obj, (const void*)(uintptr_t)mock_init_fn, 64U,
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);
    add_seg(obj, (const void*)(uintptr_t)mock_fini_fn, 64U,
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);

    if (ldso_parse_phdrs(obj, 0, phdrs, 2) < 0) return fail("parse_phdrs");
    if (strcmp(obj->soname, "libfoo.so.1") != 0
        || !obj->has_soname
        || obj->needed_count != 1
        || strcmp(obj->needed[0], "libdep.so") != 0
        || strcmp(obj->runpath, "/opt/lib") != 0
        || strcmp(obj->rpath, "/old/rpath") != 0
        || obj->init_fn != (uintptr_t)mock_init_fn
        || obj->fini_fn != (uintptr_t)mock_fini_fn
        || obj->relro_start != (uintptr_t)relro_buf
        || obj->relro_size != sizeof(relro_buf)) {
        return fail("dynamic metadata mismatch");
    }

    if (ldso_relocate_object(&state, obj, mock_resolve) < 0) {
        return fail("relocate_object failed");
    }
    if (slots[0] != 0x40ULL || slots[1] != 0x4455667FULL
        || slots[2] != 0x44556677ULL || slots[3] != g_mock_target_value
        || slots[4] != 0ULL || slots[5] != 0x44556677ULL
        || slots[6] != 0x1122334455667788ULL) {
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

    // Verify relocation targeting read-only segment fails (SR-SEC-07).
    uint64_t ro_slot = 0;
    add_seg(obj, &ro_slot, sizeof(ro_slot), LDSO_SEG_PROT_R);
    LdsoElf64Rela ro_rela = {
        .r_offset = (uint64_t)(uintptr_t)&ro_slot,
        .r_info = R_AARCH64_RELATIVE,
        .r_addend = 0x10,
    };
    obj->relocated = 0;
    obj->rela = &ro_rela;
    obj->relasz = sizeof(ro_rela);
    if (ldso_relocate_object(&state, obj, mock_resolve) == 0) {
        return fail("reloc into read-only segment should fail");
    }

    // Verify relocation targeting out-of-bounds address fails (SR-SEC-07).
    uint64_t unmapped_slot = 0;
    LdsoElf64Rela oob_rela = {
        .r_offset = (uint64_t)(uintptr_t)&unmapped_slot,
        .r_info = R_AARCH64_RELATIVE,
        .r_addend = 0x10,
    };
    obj->relocated = 0;
    obj->rela = &oob_rela;
    obj->relasz = sizeof(oob_rela);
    if (ldso_relocate_object(&state, obj, mock_resolve) == 0) {
        return fail("OOB relocation target should fail");
    }

    // Verify OOB sym_idx fails (SR-SEC-07).
    LdsoElf64Rela oob_sym = {
        .r_offset = (uint64_t)(uintptr_t)&slots[0],
        .r_info = ((uint64_t)99 << 32) | R_AARCH64_GLOB_DAT,
    };
    obj->relocated = 0;
    obj->rela = &oob_sym;
    obj->relasz = sizeof(oob_sym);
    if (ldso_relocate_object(&state, obj, mock_resolve) == 0) {
        return fail("OOB sym_idx should fail");
    }

    // Verify R_AARCH64_COPY exceeding writable target bounds fails (SR-SEC-07).
    LdsoElf64Rela oob_copy = {
        .r_offset = (uint64_t)(uintptr_t)&slots[6] + 4U,
        .r_info = ((uint64_t)2 << 32) | R_AARCH64_COPY,
    };
    obj->relocated = 0;
    obj->rela = &oob_copy;
    obj->relasz = sizeof(oob_copy);
    if (ldso_relocate_object(&state, obj, mock_resolve) == 0) {
        return fail("OOB R_AARCH64_COPY should fail");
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
        { .p_type = PT_DYNAMIC, .p_vaddr = (uint64_t)(uintptr_t)dyn, .p_memsz = sizeof(dyn) },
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
    add_seg(obj, strtab, sizeof(strtab), LDSO_SEG_PROT_R);
    add_seg(obj, syms, sizeof(syms), LDSO_SEG_PROT_R);
    add_seg(obj, rela, sizeof(rela), LDSO_SEG_PROT_R);
    add_seg(obj, dyn, sizeof(dyn), LDSO_SEG_PROT_R);
    add_seg(obj, tls_template, sizeof(tls_template), LDSO_SEG_PROT_R);
    add_seg(obj, slots, sizeof(slots), LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);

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

    // Verify invalid PT_TLS (filesz > memsz and non-power-of-two align) fail.
    LdsoObject bad_obj;
    memset(&bad_obj, 0, sizeof(bad_obj));
    add_seg(&bad_obj, tls_template, sizeof(tls_template), LDSO_SEG_PROT_R);
    LdsoElf64Phdr bad_tls1 = {
        .p_type = PT_TLS,
        .p_vaddr = (uint64_t)(uintptr_t)tls_template,
        .p_filesz = 32,
        .p_memsz = 16,
        .p_align = 16,
    };
    if (ldso_parse_phdrs(&bad_obj, 0, &bad_tls1, 1) == 0) {
        return fail("PT_TLS with filesz > memsz should fail");
    }
    LdsoElf64Phdr bad_tls2 = {
        .p_type = PT_TLS,
        .p_vaddr = (uint64_t)(uintptr_t)tls_template,
        .p_filesz = 16,
        .p_memsz = 32,
        .p_align = 24,
    };
    if (ldso_parse_phdrs(&bad_obj, 0, &bad_tls2, 1) == 0) {
        return fail("PT_TLS with non-power-of-two align should fail");
    }
    return 0;
}

static int test_hashed_lookup_reuse_and_cycles(void) {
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
    gnu_obj.strsz = sizeof(strtab);
    gnu_obj.symtab = syms;
    gnu_obj.sym_count = 3U;
    gnu_obj.gnu_hash = gnu_hash_tab;

    LdsoObject sysv_obj;
    memset(&sysv_obj, 0, sizeof(sysv_obj));
    sysv_obj.load_bias = 0x20000ULL;
    sysv_obj.strtab = strtab;
    sysv_obj.strsz = sizeof(strtab);
    sysv_obj.symtab = syms;
    sysv_obj.sym_count = 3U;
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

    // Cyclic SysV hash chain (1 -> 2 -> 1) must terminate cleanly (SR-SEC-07).
    uint32_t cyclic_sysv[2 + 1 + 3] = {
        1, 3,
        1,
        0, 2, 1,
    };
    sysv_obj.sysv_hash = cyclic_sysv;
    if (ldso_lookup_in_object(&sysv_obj, "nonexistent", &addr, &sym) == 0) {
        return fail("cyclic sysv chain should return -1");
    }

    // Unterminated GNU hash chain (no bit 0 terminator) must terminate at sym_count.
    uint32_t unterm_gnu[9] = { 1, 1, 1, 6, 0, 0, 1, 0, 0 };
    *(uint64_t*)(void*)&unterm_gnu[4] = ~0ULL;
    unterm_gnu[7] = ldso_gnu_hash("gamma") & ~1U;
    unterm_gnu[8] = ldso_gnu_hash("delta") & ~1U;
    gnu_obj.gnu_hash = unterm_gnu;
    if (ldso_lookup_in_object(&gnu_obj, "nonexistent", &addr, &sym) == 0) {
        return fail("unterminated gnu hash should return -1");
    }
    return 0;
}

static int test_auxv_rpath_canon_and_lock(void) {
    // Test canonical path normalization (SR-SEC-26).
    char canon[LDSO_PATH_MAX];
    if (ldso_canonicalize_path("/opt/a//sub/.././libfoo.so",
                               canon, sizeof(canon)) != 0
        || strcmp(canon, "/opt/a/libfoo.so") != 0) {
        return fail("canonicalize path");
    }

    // Test AT_SECURE and uid != euid detection (SR-SEC-08).
    LdsoState state;
    memset(&state, 0, sizeof(state));
    uintptr_t aux_normal[] = {
        AT_UID, 1000, AT_EUID, 1000, AT_GID, 1000, AT_EGID, 1000,
        AT_SECURE, 0, AT_RANDOM, 0x12345678ULL, AT_NULL, 0,
    };
    ldso_parse_auxv(&state, aux_normal);
    if (state.secure != 0 || state.aux_random != 0x12345678ULL) {
        return fail("auxv normal parse");
    }
    uintptr_t aux_sec[] = { AT_SECURE, 1, AT_NULL, 0 };
    ldso_parse_auxv(&state, aux_sec);
    if (state.secure != 1) return fail("auxv AT_SECURE=1");

    memset(&state, 0, sizeof(state));
    uintptr_t aux_setuid[] = { AT_UID, 1000, AT_EUID, 0, AT_NULL, 0 };
    ldso_parse_auxv(&state, aux_setuid);
    if (state.secure != 1) return fail("auxv uid!=euid should set secure");

    // Test $ORIGIN / $LIB / $PLATFORM expansion (GAP-03 & SR-SEC-08).
    char expanded[LDSO_PATH_MAX];
    const char* r1 = "$ORIGIN/../${LIB}/$PLATFORM";
    if (ldso_expand_rpath_entry(r1, strlen(r1), "/opt/app/bin/prog", 0,
                                expanded, sizeof(expanded)) != 0
        || strcmp(expanded, "/opt/app/bin/../lib/aarch64") != 0) {
        return fail("rpath token expansion");
    }
    // Under secure mode, relative RPATH and .. traversal must be rejected.
    const char* r_rel = "relative/lib";
    if (ldso_expand_rpath_entry(r_rel, strlen(r_rel), "/opt/app/bin/prog", 1,
                                expanded, sizeof(expanded)) == 0) {
        return fail("secure mode should reject relative rpath");
    }
    if (ldso_expand_rpath_entry(r1, strlen(r1), "/opt/app/bin/prog", 1,
                                expanded, sizeof(expanded)) == 0) {
        return fail("secure mode should reject .. in rpath");
    }
    const char* r_abs = "${ORIGIN}/libs";
    if (ldso_expand_rpath_entry(r_abs, strlen(r_abs), "/opt/app/bin/prog", 1,
                                expanded, sizeof(expanded)) != 0
        || strcmp(expanded, "/opt/app/bin/libs") != 0) {
        return fail("secure mode should allow absolute $ORIGIN without ..");
    }

    // Test recursive lock and per-thread dlerror (GAP-02).
    ldso_lock_acquire(&state.lock);
    ldso_lock_acquire(&state.lock);
    ld_set_error(&state, "err: ", "detail");
    char* err1 = ld_get_error(&state);
    char* err2 = ld_get_error(&state);
    ldso_lock_release(&state.lock);
    ldso_lock_release(&state.lock);
    if (!err1 || strcmp(err1, "err: detail") != 0 || err2 != NULL) {
        return fail("dlerror roundtrip");
    }
    return 0;
}

static uintptr_t g_unmapped_bases[32];
static size_t g_unmapped_count = 0;

void ldso_unmap_object(LdsoObject* obj) {
    if (!obj) return;
    if (obj->map_base && obj->map_end > obj->map_base
        && g_unmapped_count < 32U) {
        g_unmapped_bases[g_unmapped_count++] = obj->map_base;
    }
    obj->segment_count = 0;
    obj->map_base = 0;
    obj->map_end = 0;
}

static int test_symbol_versioning(void) {
    // Defining object string table:
    // 0: ""
    // 1: "foo"
    // 5: "bar"
    // 9: "VERS_1.0"
    // 18: "VERS_2.0"
    // 27: "libver.so.1"
    static const char def_strtab[] =
        "\0foo\0bar\0VERS_1.0\0VERS_2.0\0libver.so.1";
    static const LdsoElf64Sym def_syms[] = {
        { 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x100 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x200 },
        { .st_name = 5, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x300 },
    };
    static const uint16_t def_versym[] = {
        0,
        (uint16_t)(2U | VER_NDX_HIDDEN), // foo@VERS_1.0 (hidden)
        3U,                              // foo@@VERS_2.0 (default)
        VER_NDX_GLOBAL,                  // bar (unversioned global)
    };

    typedef struct {
        LdsoElf64Verdef vd;
        LdsoElf64Verdaux vda;
    } VerdefEntry;

    VerdefEntry def_verdefs[2];
    memset(def_verdefs, 0, sizeof(def_verdefs));
    def_verdefs[0].vd = (LdsoElf64Verdef){
        .vd_version = VER_DEF_CURRENT,
        .vd_flags = 0,
        .vd_ndx = 2,
        .vd_cnt = 1,
        .vd_hash = ldso_sysv_hash("VERS_1.0"),
        .vd_aux = (uint32_t)sizeof(LdsoElf64Verdef),
        .vd_next = (uint32_t)sizeof(VerdefEntry),
    };
    def_verdefs[0].vda = (LdsoElf64Verdaux){ .vda_name = 9, .vda_next = 0 };
    def_verdefs[1].vd = (LdsoElf64Verdef){
        .vd_version = VER_DEF_CURRENT,
        .vd_flags = 0,
        .vd_ndx = 3,
        .vd_cnt = 1,
        .vd_hash = ldso_sysv_hash("VERS_2.0"),
        .vd_aux = (uint32_t)sizeof(LdsoElf64Verdef),
        .vd_next = 0,
    };
    def_verdefs[1].vda = (LdsoElf64Verdaux){ .vda_name = 18, .vda_next = 0 };

    uint32_t def_sysv[2 + 1 + 4] = {
        1, 4,
        1,
        0, 2, 3, 0,
    };
    struct {
        uint32_t nbuckets;
        uint32_t symoffset;
        uint32_t bloom_size;
        uint32_t bloom_shift;
        uint64_t bloom[1];
        uint32_t buckets[1];
        uint32_t chains[3];
    } def_gnu = {
        .nbuckets = 1,
        .symoffset = 1,
        .bloom_size = 1,
        .bloom_shift = 6,
        .bloom = { ~0ULL },
        .buckets = { 1 },
        .chains = {
            ldso_gnu_hash("foo") & ~1U,
            ldso_gnu_hash("foo") & ~1U,
            ldso_gnu_hash("bar") | 1U,
        },
    };

    LdsoElf64Dyn def_dyn[] = {
        { .d_tag = DT_STRTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)def_strtab },
        { .d_tag = DT_STRSZ, .d_un.d_val = sizeof(def_strtab) },
        { .d_tag = DT_SYMTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)def_syms },
        { .d_tag = DT_HASH, .d_un.d_ptr = (uint64_t)(uintptr_t)def_sysv },
        { .d_tag = DT_GNU_HASH, .d_un.d_ptr = (uint64_t)(uintptr_t)&def_gnu },
        { .d_tag = DT_SONAME, .d_un.d_val = 27 },
        { .d_tag = DT_VERSYM, .d_un.d_ptr = (uint64_t)(uintptr_t)def_versym },
        { .d_tag = DT_VERDEF, .d_un.d_ptr = (uint64_t)(uintptr_t)def_verdefs },
        { .d_tag = DT_VERDEFNUM, .d_un.d_val = 2 },
        { .d_tag = DT_FLAGS_1, .d_un.d_val = DF_1_NODELETE },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };

    // Requester object with DT_VERNEED requesting VERS_1.0, VERS_2.0, VERS_3.0.
    // 0: ""
    // 1: "foo"
    // 5: "bar"
    // 9: "libver.so.1"
    // 21: "VERS_1.0"
    // 30: "VERS_2.0"
    // 39: "VERS_3.0"
    static const char req_strtab[] =
        "\0foo\0bar\0libver.so.1\0VERS_1.0\0VERS_2.0\0VERS_3.0";
    static const LdsoElf64Sym req_syms[] = {
        { 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF }, // foo@VERS_1.0
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF }, // foo@VERS_2.0
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF }, // foo (unversioned)
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF }, // foo@VERS_3.0
        { .st_name = 5, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF }, // bar
    };
    static const uint16_t req_versym[] = { 0, 2, 3, VER_NDX_GLOBAL, 4, VER_NDX_GLOBAL };
    uint32_t req_sysv[2 + 1 + 6] = { 1, 6, 0, 0, 0, 0, 0, 0, 0 };

    typedef struct {
        LdsoElf64Verneed vn;
        LdsoElf64Vernaux aux[3];
    } VerneedTable;

    VerneedTable req_verneed;
    memset(&req_verneed, 0, sizeof(req_verneed));
    req_verneed.vn = (LdsoElf64Verneed){
        .vn_version = VER_NEED_CURRENT,
        .vn_cnt = 3,
        .vn_file = 9,
        .vn_aux = (uint32_t)sizeof(LdsoElf64Verneed),
        .vn_next = 0,
    };
    req_verneed.aux[0] = (LdsoElf64Vernaux){
        .vna_hash = ldso_sysv_hash("VERS_1.0"),
        .vna_flags = 0,
        .vna_other = 2,
        .vna_name = 21,
        .vna_next = (uint32_t)sizeof(LdsoElf64Vernaux),
    };
    req_verneed.aux[1] = (LdsoElf64Vernaux){
        .vna_hash = ldso_sysv_hash("VERS_2.0"),
        .vna_flags = 0,
        .vna_other = 3,
        .vna_name = 30,
        .vna_next = (uint32_t)sizeof(LdsoElf64Vernaux),
    };
    req_verneed.aux[2] = (LdsoElf64Vernaux){
        .vna_hash = ldso_sysv_hash("VERS_3.0"),
        .vna_flags = 0,
        .vna_other = 4,
        .vna_name = 39,
        .vna_next = 0,
    };

    uint64_t reloc_slots[4] = { 0 };
    LdsoElf64Rela req_rela[4] = {
        { .r_offset = (uint64_t)(uintptr_t)&reloc_slots[0], .r_info = ((uint64_t)1 << 32) | R_AARCH64_GLOB_DAT },
        { .r_offset = (uint64_t)(uintptr_t)&reloc_slots[1], .r_info = ((uint64_t)2 << 32) | R_AARCH64_GLOB_DAT },
        { .r_offset = (uint64_t)(uintptr_t)&reloc_slots[2], .r_info = ((uint64_t)3 << 32) | R_AARCH64_GLOB_DAT },
        { .r_offset = (uint64_t)(uintptr_t)&reloc_slots[3], .r_info = ((uint64_t)5 << 32) | R_AARCH64_GLOB_DAT },
    };
    LdsoElf64Dyn req_dyn[] = {
        { .d_tag = DT_STRTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)req_strtab },
        { .d_tag = DT_STRSZ, .d_un.d_val = sizeof(req_strtab) },
        { .d_tag = DT_SYMTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)req_syms },
        { .d_tag = DT_HASH, .d_un.d_ptr = (uint64_t)(uintptr_t)req_sysv },
        { .d_tag = DT_VERSYM, .d_un.d_ptr = (uint64_t)(uintptr_t)req_versym },
        { .d_tag = DT_VERNEED, .d_un.d_ptr = (uint64_t)(uintptr_t)&req_verneed },
        { .d_tag = DT_VERNEEDNUM, .d_un.d_val = 1 },
        { .d_tag = DT_RELA, .d_un.d_ptr = (uint64_t)(uintptr_t)req_rela },
        { .d_tag = DT_RELASZ, .d_un.d_val = sizeof(req_rela) },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };

    LdsoState state;
    memset(&state, 0, sizeof(state));
    state.object_count = 2;

    LdsoObject* req_obj = &state.objects[0];
    req_obj->used = 1;
    req_obj->global = 1;
    req_obj->load_bias = 0;
    add_seg(req_obj, req_strtab, sizeof(req_strtab), LDSO_SEG_PROT_R);
    add_seg(req_obj, req_syms, sizeof(req_syms), LDSO_SEG_PROT_R);
    add_seg(req_obj, req_sysv, sizeof(req_sysv), LDSO_SEG_PROT_R);
    add_seg(req_obj, req_versym, sizeof(req_versym), LDSO_SEG_PROT_R);
    add_seg(req_obj, &req_verneed, sizeof(req_verneed), LDSO_SEG_PROT_R);
    add_seg(req_obj, req_rela, sizeof(req_rela), LDSO_SEG_PROT_R);
    add_seg(req_obj, req_dyn, sizeof(req_dyn), LDSO_SEG_PROT_R);
    add_seg(req_obj, reloc_slots, sizeof(reloc_slots), LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);
    if (ldso_parse_dynamic(req_obj, 0, req_dyn) < 0) {
        return fail("parse requester verneed/versym");
    }

    LdsoObject* def_obj = &state.objects[1];
    def_obj->used = 1;
    def_obj->global = 1;
    def_obj->load_bias = 0x50000ULL;
    add_seg(def_obj, def_strtab, sizeof(def_strtab), LDSO_SEG_PROT_R);
    add_seg(def_obj, def_syms, sizeof(def_syms), LDSO_SEG_PROT_R);
    add_seg(def_obj, def_sysv, sizeof(def_sysv), LDSO_SEG_PROT_R);
    add_seg(def_obj, &def_gnu, sizeof(def_gnu), LDSO_SEG_PROT_R);
    add_seg(def_obj, def_versym, sizeof(def_versym), LDSO_SEG_PROT_R);
    add_seg(def_obj, def_verdefs, sizeof(def_verdefs), LDSO_SEG_PROT_R);
    add_seg(def_obj, def_dyn, sizeof(def_dyn), LDSO_SEG_PROT_R);
    if (ldso_parse_dynamic(def_obj, 0, def_dyn) < 0) {
        return fail("parse def verdef/versym");
    }
    if (!def_obj->nodelete) {
        return fail("DF_1_NODELETE should set nodelete");
    }

    // End-to-end relocation with GNU hash on def_obj:
    // slot 0 -> foo@VERS_1.0 (hidden 0x50100), slot 1 -> foo@VERS_2.0 (0x50200),
    // slot 2 -> unversioned foo (skips hidden 0x50100, binds 0x50200),
    // slot 3 -> bar (VER_NDX_GLOBAL -> 0x50300).
    if (ldso_relocate_object(&state, req_obj, ldso_resolve_symbol_versioned) < 0) {
        return fail("versioned relocate_object (gnu hash)");
    }
    if (reloc_slots[0] != 0x50100ULL || reloc_slots[1] != 0x50200ULL
        || reloc_slots[2] != 0x50200ULL || reloc_slots[3] != 0x50300ULL) {
        return fail("versioned relocation values mismatch (gnu hash)");
    }

    // Verify SysV hash path matches identically.
    def_obj->gnu_hash = NULL;
    memset(reloc_slots, 0, sizeof(reloc_slots));
    req_obj->relocated = 0;
    ldso_invalidate_resolve_cache(&state);
    if (ldso_relocate_object(&state, req_obj, ldso_resolve_symbol_versioned) < 0) {
        return fail("versioned relocate_object (sysv hash)");
    }
    if (reloc_slots[0] != 0x50100ULL || reloc_slots[1] != 0x50200ULL
        || reloc_slots[2] != 0x50200ULL || reloc_slots[3] != 0x50300ULL) {
        return fail("versioned relocation values mismatch (sysv hash)");
    }

    // Verify missing version VERS_3.0 fails resolution.
    LdsoSymVersion v3;
    uint64_t addr = 0;
    if (!ldso_get_sym_version(req_obj, 4, &v3)
        || strcmp(v3.name, "VERS_3.0") != 0) {
        return fail("extract VERS_3.0 from verneed");
    }
    if (ldso_resolve_symbol_versioned(&state, req_obj, "foo", &v3, 0,
                                      &addr, NULL, NULL) == 0) {
        return fail("VERS_3.0 should not match def_obj");
    }

    // Verify unversioned defining object satisfies versioned lookups per gABI.
    def_obj->versym = NULL;
    def_obj->verdef = NULL;
    def_obj->verdef_num = 0;
    ldso_invalidate_resolve_cache(&state);
    if (ldso_resolve_symbol_versioned(&state, req_obj, "foo", &v3, 0,
                                      &addr, NULL, NULL) != 0
        || addr != 0x50100ULL) {
        return fail("unversioned provider should satisfy versioned lookup");
    }

    // Bounds rejection tests for malformed verdef / verneed / versym.
    LdsoObject bad;
    // 1. OOB versym
    memset(&bad, 0, sizeof(bad));
    add_seg(&bad, def_strtab, sizeof(def_strtab), LDSO_SEG_PROT_R);
    add_seg(&bad, def_syms, sizeof(def_syms), LDSO_SEG_PROT_R);
    add_seg(&bad, def_sysv, sizeof(def_sysv), LDSO_SEG_PROT_R);
    add_seg(&bad, def_dyn, sizeof(def_dyn), LDSO_SEG_PROT_R);
    add_seg(&bad, &def_gnu, sizeof(def_gnu), LDSO_SEG_PROT_R);
    add_seg(&bad, def_verdefs, sizeof(def_verdefs), LDSO_SEG_PROT_R);
    // def_versym deliberately omitted from segments -> must fail.
    if (ldso_parse_dynamic(&bad, 0, def_dyn) == 0) {
        return fail("OOB DT_VERSYM should be rejected");
    }

    // 2. Bad vd_version
    VerdefEntry bad_vd = def_verdefs[0];
    bad_vd.vd.vd_version = 99;
    bad_vd.vd.vd_next = 0;
    LdsoElf64Dyn bad_vd_dyn[] = {
        { .d_tag = DT_STRTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)def_strtab },
        { .d_tag = DT_STRSZ, .d_un.d_val = sizeof(def_strtab) },
        { .d_tag = DT_SYMTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)def_syms },
        { .d_tag = DT_HASH, .d_un.d_ptr = (uint64_t)(uintptr_t)def_sysv },
        { .d_tag = DT_VERDEF, .d_un.d_ptr = (uint64_t)(uintptr_t)&bad_vd },
        { .d_tag = DT_VERDEFNUM, .d_un.d_val = 1 },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };
    memset(&bad, 0, sizeof(bad));
    add_seg(&bad, def_strtab, sizeof(def_strtab), LDSO_SEG_PROT_R);
    add_seg(&bad, def_syms, sizeof(def_syms), LDSO_SEG_PROT_R);
    add_seg(&bad, def_sysv, sizeof(def_sysv), LDSO_SEG_PROT_R);
    add_seg(&bad, &bad_vd, sizeof(bad_vd), LDSO_SEG_PROT_R);
    add_seg(&bad, bad_vd_dyn, sizeof(bad_vd_dyn), LDSO_SEG_PROT_R);
    if (ldso_parse_dynamic(&bad, 0, bad_vd_dyn) == 0) {
        return fail("bad vd_version should be rejected");
    }

    // 3. OOB vda_name >= strsz
    bad_vd.vd.vd_version = VER_DEF_CURRENT;
    bad_vd.vda.vda_name = (uint32_t)sizeof(def_strtab) + 10U;
    memset(&bad, 0, sizeof(bad));
    add_seg(&bad, def_strtab, sizeof(def_strtab), LDSO_SEG_PROT_R);
    add_seg(&bad, def_syms, sizeof(def_syms), LDSO_SEG_PROT_R);
    add_seg(&bad, def_sysv, sizeof(def_sysv), LDSO_SEG_PROT_R);
    add_seg(&bad, &bad_vd, sizeof(bad_vd), LDSO_SEG_PROT_R);
    add_seg(&bad, bad_vd_dyn, sizeof(bad_vd_dyn), LDSO_SEG_PROT_R);
    if (ldso_parse_dynamic(&bad, 0, bad_vd_dyn) == 0) {
        return fail("OOB vda_name should be rejected");
    }

    // 4. Zero vd_next with verdef_num == 2 (truncated/cyclic)
    bad_vd.vda.vda_name = 9;
    bad_vd.vd.vd_next = 0;
    bad_vd_dyn[5].d_un.d_val = 2;
    memset(&bad, 0, sizeof(bad));
    add_seg(&bad, def_strtab, sizeof(def_strtab), LDSO_SEG_PROT_R);
    add_seg(&bad, def_syms, sizeof(def_syms), LDSO_SEG_PROT_R);
    add_seg(&bad, def_sysv, sizeof(def_sysv), LDSO_SEG_PROT_R);
    add_seg(&bad, &bad_vd, sizeof(bad_vd), LDSO_SEG_PROT_R);
    add_seg(&bad, bad_vd_dyn, sizeof(bad_vd_dyn), LDSO_SEG_PROT_R);
    if (ldso_parse_dynamic(&bad, 0, bad_vd_dyn) == 0) {
        return fail("zero vd_next with verdef_num=2 should be rejected");
    }

    // 5. Malformed DT_VERNEED (OOB vna_name)
    VerneedTable bad_vn = req_verneed;
    bad_vn.aux[1].vna_name = (uint32_t)sizeof(req_strtab) + 5U;
    LdsoElf64Dyn bad_vn_dyn[] = {
        { .d_tag = DT_STRTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)req_strtab },
        { .d_tag = DT_STRSZ, .d_un.d_val = sizeof(req_strtab) },
        { .d_tag = DT_SYMTAB, .d_un.d_ptr = (uint64_t)(uintptr_t)req_syms },
        { .d_tag = DT_HASH, .d_un.d_ptr = (uint64_t)(uintptr_t)req_sysv },
        { .d_tag = DT_VERNEED, .d_un.d_ptr = (uint64_t)(uintptr_t)&bad_vn },
        { .d_tag = DT_VERNEEDNUM, .d_un.d_val = 1 },
        { .d_tag = DT_NULL, .d_un.d_val = 0 },
    };
    memset(&bad, 0, sizeof(bad));
    add_seg(&bad, req_strtab, sizeof(req_strtab), LDSO_SEG_PROT_R);
    add_seg(&bad, req_syms, sizeof(req_syms), LDSO_SEG_PROT_R);
    add_seg(&bad, req_sysv, sizeof(req_sysv), LDSO_SEG_PROT_R);
    add_seg(&bad, &bad_vn, sizeof(bad_vn), LDSO_SEG_PROT_R);
    add_seg(&bad, bad_vn_dyn, sizeof(bad_vn_dyn), LDSO_SEG_PROT_R);
    if (ldso_parse_dynamic(&bad, 0, bad_vn_dyn) == 0) {
        return fail("OOB vna_name should be rejected");
    }

    // 6. Malformed DT_VERNEED (zero vna_next with vn_cnt=3)
    bad_vn = req_verneed;
    bad_vn.aux[0].vna_next = 0;
    memset(&bad, 0, sizeof(bad));
    add_seg(&bad, req_strtab, sizeof(req_strtab), LDSO_SEG_PROT_R);
    add_seg(&bad, req_syms, sizeof(req_syms), LDSO_SEG_PROT_R);
    add_seg(&bad, req_sysv, sizeof(req_sysv), LDSO_SEG_PROT_R);
    add_seg(&bad, &bad_vn, sizeof(bad_vn), LDSO_SEG_PROT_R);
    add_seg(&bad, bad_vn_dyn, sizeof(bad_vn_dyn), LDSO_SEG_PROT_R);
    if (ldso_parse_dynamic(&bad, 0, bad_vn_dyn) == 0) {
        return fail("zero vna_next with vn_cnt=3 should be rejected");
    }

    return 0;
}

static int test_dynamic_tls_dtv(void) {
    static const uint8_t boot_img[16] = {
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
        0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0, 0x01,
    };
    static const uint8_t small_img_a[16] = {
        0xAA, 0xBB, 0xCC, 0xDD, 1, 2, 3, 4,
        5, 6, 7, 8, 9, 10, 11, 12,
    };
    static const uint8_t small_img_b[16] = {
        0x55, 0x66, 0x77, 0x88, 9, 8, 7, 6,
        5, 4, 3, 2, 1, 0xEE, 0xFF, 0x42,
    };
    static uint8_t big_img[64];
    for (size_t i = 0; i < sizeof(big_img); i++) {
        big_img[i] = (uint8_t)(0xA0U + i);
    }

    LdsoState state;
    memset(&state, 0, sizeof(state));
    state.object_count = 1;
    state.objects[0].used = 1;
    state.objects[0].is_main = 1;
    state.objects[0].has_tls = 1;
    state.objects[0].tls_init_image = (uintptr_t)boot_img;
    state.objects[0].tls_filesz = sizeof(boot_img);
    state.objects[0].tls_memsz = 32;
    state.objects[0].tls_align = 16;

    if (ldso_tls_init(&state) < 0) return fail("ldso_tls_init");
    if (state.objects[0].tls_modid != 1 || state.objects[0].tls_is_dynamic != 0) {
        ldso_tls_destroy_all(&state);
        return fail("bootstrap TLS metadata");
    }

    // Verify bootstrap static TLS lookup uses tp + tls_offset.
    size_t q_boot[2] = { 1, 4 };
    uintptr_t tp_main = state.tls_tp;
    uint8_t fake_worker_tls[256];
    memset(fake_worker_tls, 0, sizeof(fake_worker_tls));
    uintptr_t tp_worker1 = (uintptr_t)&fake_worker_tls[64];
    uintptr_t tp_worker2 = (uintptr_t)&fake_worker_tls[128];

    void* boot_p = ldso_tls_get_addr_for_tp(&state, tp_main, q_boot);
    if ((uintptr_t)boot_p != tp_main + state.objects[0].tls_offset + 4U
        || *(uint8_t*)boot_p != 0x50U) {
        ldso_tls_destroy_all(&state);
        return fail("bootstrap static __tls_get_addr");
    }

    // Add a small dlopen() dynamic TLS module (slot 1) and a large 32 KiB
    // dlopen() dynamic TLS module exceeding the 16 KiB static surplus (slot 2).
    state.object_count = 3;
    LdsoObject* small_obj = &state.objects[1];
    small_obj->used = 1;
    small_obj->has_tls = 1;
    small_obj->tls_init_image = (uintptr_t)small_img_a;
    small_obj->tls_filesz = sizeof(small_img_a);
    small_obj->tls_memsz = 64;
    small_obj->tls_align = 32;

    LdsoObject* big_obj = &state.objects[2];
    big_obj->used = 1;
    big_obj->has_tls = 1;
    big_obj->tls_init_image = (uintptr_t)big_img;
    big_obj->tls_filesz = sizeof(big_img);
    big_obj->tls_memsz = 32768U; // > LDSO_TLS_SURPLUS (16384)
    big_obj->tls_align = 256U;

    if (ldso_tls_assign_object(&state, small_obj) < 0) {
        ldso_tls_destroy_all(&state);
        return fail("assign small dynamic TLS");
    }
    if (ldso_tls_assign_object(&state, big_obj) < 0) {
        ldso_tls_destroy_all(&state);
        return fail("assign >16KiB dynamic TLS");
    }
    if (!small_obj->tls_is_dynamic || !small_obj->tls_no_static_offset
        || !big_obj->tls_is_dynamic || !big_obj->tls_no_static_offset) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic TLS flags mismatch");
    }

    // Lazy per-thread allocation for big >16KiB module on 3 distinct threads.
    size_t q_big[2] = { (size_t)big_obj->tls_modid, 0 };
    uint8_t* p_main = (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_main, q_big);
    uint8_t* p_w1 = (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker1, q_big);
    uint8_t* p_w2 = (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker2, q_big);
    if (!p_main || !p_w1 || !p_w2
        || p_main == p_w1 || p_main == p_w2 || p_w1 == p_w2) {
        ldso_tls_destroy_all(&state);
        return fail("per-thread dynamic TLS blocks must be distinct");
    }
    if (((uintptr_t)p_main & 255U) != 0U || ((uintptr_t)p_w1 & 255U) != 0U) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic TLS alignment >= 256");
    }
    if (memcmp(p_main, big_img, sizeof(big_img)) != 0
        || memcmp(p_w1, big_img, sizeof(big_img)) != 0
        || p_main[64] != 0 || p_main[32767] != 0
        || p_w1[64] != 0 || p_w1[32767] != 0) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic TLS init image / tbss zeroing");
    }

    // Mutate per-thread state and verify isolation & caching.
    p_main[0] = 0x11U;
    p_main[32000] = 0x22U;
    p_w1[0] = 0x33U;
    size_t q_big_off[2] = { (size_t)big_obj->tls_modid, 32000 };
    uint8_t* p_main_off =
        (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_main, q_big_off);
    uint8_t* p_w1_again =
        (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker1, q_big);
    if (p_main_off != p_main + 32000 || *p_main_off != 0x22U
        || p_w1_again != p_w1 || p_w1_again[0] != 0x33U || p_w2[0] != 0xA0U) {
        ldso_tls_destroy_all(&state);
        return fail("per-thread dynamic TLS isolation/caching");
    }

    // Test modid recycling & generation invalidation on dlclose.
    uint64_t modid_small = small_obj->tls_modid;
    uint64_t gen_small_old = small_obj->tls_generation;
    size_t q_small[2] = { (size_t)modid_small, 0 };
    uint8_t* s_w1 =
        (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker1, q_small);
    if (!s_w1 || s_w1[0] != 0xAAU) {
        ldso_tls_destroy_all(&state);
        return fail("small dynamic TLS init");
    }
    s_w1[0] = 0x99U; // dirty value that must NEVER survive dlclose+reuse

    ldso_tls_invalidate_object(&state, small_obj);
    memset(small_obj, 0, sizeof(*small_obj));

    // Re-populate slot 1 with a different TLS template.
    small_obj->used = 1;
    small_obj->has_tls = 1;
    small_obj->tls_init_image = (uintptr_t)small_img_b;
    small_obj->tls_filesz = sizeof(small_img_b);
    small_obj->tls_memsz = 64;
    small_obj->tls_align = 16;
    if (ldso_tls_assign_object(&state, small_obj) < 0) {
        ldso_tls_destroy_all(&state);
        return fail("reassign recycled modid");
    }
    if (small_obj->tls_modid != modid_small
        || small_obj->tls_generation <= gen_small_old) {
        ldso_tls_destroy_all(&state);
        return fail("modid recycling / generation bump");
    }

    // Verify stale generation detection even when an entry is still present
    // with an older generation.
    uint8_t* s_w1_new =
        (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker1, q_small);
    if (!s_w1_new || memcmp(s_w1_new, small_img_b, sizeof(small_img_b)) != 0
        || s_w1_new[0] != 0x55U) {
        ldso_tls_destroy_all(&state);
        return fail("recycled modid returned stale TLS data");
    }
    // Simulate a stale DTV generation directly and ensure lazy replacement works.
    s_w1_new[0] = 0xFEU;
    small_obj->tls_generation = ++state.tls_generation;
    uint8_t* s_w1_refreshed =
        (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker1, q_small);
    if (!s_w1_refreshed || s_w1_refreshed[0] != 0x55U) {
        ldso_tls_destroy_all(&state);
        return fail("lazy generation mismatch replacement");
    }

    ldso_atexit_destroy_all(&state);
    ldso_tls_destroy_all(&state);
    return 0;
}

static LdsoState* g_dlclose_test_state = NULL;
static int g_fini_log[16];
static size_t g_fini_log_len = 0;
static int g_fini_saw_locked = 0;

static void record_fini(int id) {
    if (g_dlclose_test_state && g_dlclose_test_state->lock.lock != 0U) {
        g_fini_saw_locked = 1;
    }
    if (g_fini_log_len < 16U) {
        g_fini_log[g_fini_log_len++] = id;
    }
}

static void fini_root_a0(void) { record_fini(10); }
static void fini_root_a1(void) { record_fini(11); }
static void fini_root_fn(void) { record_fini(12); }
static void fini_mida_fn(void) { record_fini(20); }
static void fini_midb_fn(void) { record_fini(30); }
static void fini_leaf_fn(void) { record_fini(40); }
static void fini_nodelete_fn(void) { record_fini(99); }
static void fini_cyc1_fn(void) { record_fini(50); }
static void fini_cyc2_fn(void) { record_fini(51); }

static int test_dlclose_deps_and_cleanup(void) {
    static const uintptr_t root_fini_arr[2] = {
        (uintptr_t)fini_root_a0,
        (uintptr_t)fini_root_a1,
    };
    static const uint8_t tls_img[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    LdsoState state;
    memset(&state, 0, sizeof(state));
    g_dlclose_test_state = &state;
    g_fini_log_len = 0;
    g_fini_saw_locked = 0;
    g_unmapped_count = 0;

    // Slot 0: main (bootstrap, nodelete)
    state.objects[0].used = 1;
    state.objects[0].is_main = 1;
    state.objects[0].nodelete = 1;
    state.objects[0].ref_count = 1;
    // Slot 1: boot_lib (bootstrap, nodelete, ref_count=2: main + root)
    state.objects[1].used = 1;
    state.objects[1].nodelete = 1;
    state.objects[1].ref_count = 2;
    state.objects[1].map_base = 0x100000ULL;
    state.objects[1].map_end = 0x104000ULL;
    state.object_count = 2;
    if (ldso_tls_init(&state) < 0) return fail("dlclose test tls_init");

    // Slot 2: lib_root (ref_count=2, deps: mid_a(3), mid_b(4), boot_lib(1))
    LdsoObject* root = &state.objects[2];
    root->used = 1;
    root->initialized = 1;
    root->global = 1;
    root->ref_count = 2;
    root->map_base = 0x200000ULL;
    root->map_end = 0x204000ULL;
    root->fini_array = root_fini_arr;
    root->fini_arraysz = sizeof(root_fini_arr);
    root->fini_fn = (uintptr_t)fini_root_fn;
    root->dep_indices[0] = 3;
    root->dep_indices[1] = 4;
    root->dep_indices[2] = 1;
    root->dep_count = 3;

    // Slot 3: lib_mid_a (ref_count=1, dep: leaf(5), has dynamic TLS)
    LdsoObject* mid_a = &state.objects[3];
    mid_a->used = 1;
    mid_a->initialized = 1;
    mid_a->ref_count = 1;
    mid_a->map_base = 0x300000ULL;
    mid_a->map_end = 0x304000ULL;
    mid_a->fini_fn = (uintptr_t)fini_mida_fn;
    mid_a->dep_indices[0] = 5;
    mid_a->dep_count = 1;
    mid_a->has_tls = 1;
    mid_a->tls_init_image = (uintptr_t)tls_img;
    mid_a->tls_filesz = sizeof(tls_img);
    mid_a->tls_memsz = 32;
    mid_a->tls_align = 16;

    // Slot 4: lib_mid_b (ref_count=1, dep: leaf(5))
    LdsoObject* mid_b = &state.objects[4];
    mid_b->used = 1;
    mid_b->initialized = 1;
    mid_b->ref_count = 1;
    mid_b->map_base = 0x400000ULL;
    mid_b->map_end = 0x404000ULL;
    mid_b->fini_fn = (uintptr_t)fini_midb_fn;
    mid_b->dep_indices[0] = 5;
    mid_b->dep_count = 1;

    // Slot 5: lib_leaf (ref_count=2 from mid_a + mid_b)
    LdsoObject* leaf = &state.objects[5];
    leaf->used = 1;
    leaf->initialized = 1;
    leaf->ref_count = 2;
    leaf->map_base = 0x500000ULL;
    leaf->map_end = 0x504000ULL;
    leaf->fini_fn = (uintptr_t)fini_leaf_fn;

    // Slot 6: lib_nodelete (nodelete=1, ref_count=1, dep: pinned_dep(7))
    LdsoObject* nodel = &state.objects[6];
    nodel->used = 1;
    nodel->initialized = 1;
    nodel->nodelete = 1;
    nodel->ref_count = 1;
    nodel->map_base = 0x600000ULL;
    nodel->map_end = 0x604000ULL;
    nodel->fini_fn = (uintptr_t)fini_nodelete_fn;
    nodel->dep_indices[0] = 7;
    nodel->dep_count = 1;

    // Slot 7: lib_pinned_dep (ref_count=1 from lib_nodelete)
    LdsoObject* pinned = &state.objects[7];
    pinned->used = 1;
    pinned->initialized = 1;
    pinned->ref_count = 1;
    pinned->map_base = 0x700000ULL;
    pinned->map_end = 0x704000ULL;

    state.object_count = 8;
    if (ldso_tls_assign_object(&state, mid_a) < 0) {
        ldso_tls_destroy_all(&state);
        return fail("assign TLS for mid_a");
    }
    size_t q_mida[2] = { (size_t)mid_a->tls_modid, 0 };
    if (!ldso_tls_get_addr_for_tp(&state, state.tls_tp, q_mida)) {
        ldso_tls_destroy_all(&state);
        return fail("allocate DTV for mid_a");
    }
    uint64_t tls_gen_before = state.tls_generation;

    // First dlclose(root): ref_count 2 -> 1, nothing unloaded.
    if (ldso_dlclose_state(&state, root) != 0
        || root->ref_count != 1 || !root->used
        || g_fini_log_len != 0 || g_unmapped_count != 0) {
        ldso_tls_destroy_all(&state);
        return fail("first dlclose should only decrement ref_count");
    }

    // Second dlclose(root): unloads root, mid_a, mid_b, leaf (diamond).
    if (ldso_dlclose_state(&state, root) != 0) {
        ldso_tls_destroy_all(&state);
        return fail("second dlclose failed");
    }
    if (g_fini_saw_locked) {
        ldso_tls_destroy_all(&state);
        return fail("destructors must run outside state->lock");
    }
    // Expected fini order: root fini_array reverse (11, 10), root fini_fn (12),
    // mid_a (20), mid_b (30), leaf (40).
    if (g_fini_log_len != 6
        || g_fini_log[0] != 11 || g_fini_log[1] != 10 || g_fini_log[2] != 12
        || g_fini_log[3] != 20 || g_fini_log[4] != 30 || g_fini_log[5] != 40) {
        ldso_tls_destroy_all(&state);
        return fail("dlclose destructor order mismatch");
    }
    if (root->used || mid_a->used || mid_b->used || leaf->used) {
        ldso_tls_destroy_all(&state);
        return fail("unloaded object slots should have used == 0");
    }
    if (!state.objects[1].used || state.objects[1].ref_count != 1) {
        ldso_tls_destroy_all(&state);
        return fail("bootstrap dependency ref_count/used mismatch");
    }
    if (g_unmapped_count != 4
        || g_unmapped_bases[0] != 0x200000ULL
        || g_unmapped_bases[1] != 0x300000ULL
        || g_unmapped_bases[2] != 0x400000ULL
        || g_unmapped_bases[3] != 0x500000ULL) {
        ldso_tls_destroy_all(&state);
        return fail("dlclose unmap set mismatch");
    }
    if (state.tls_generation <= tls_gen_before) {
        ldso_tls_destroy_all(&state);
        return fail("dlclose should advance TLS generation");
    }
    // Closing an already-freed handle must fail.
    if (ldso_dlclose_state(&state, root) == 0) {
        ldso_tls_destroy_all(&state);
        return fail("double dlclose on freed slot should fail");
    }

    // Closing a nodelete object must keep it and its dependency alive.
    if (ldso_dlclose_state(&state, nodel) != 0
        || !nodel->used || !pinned->used || pinned->ref_count != 1
        || g_fini_log_len != 6 || g_unmapped_count != 4) {
        ldso_tls_destroy_all(&state);
        return fail("nodelete object should remain resident");
    }

    // Test cyclic dependency unload (reusing freed slots 2 & 3).
    LdsoObject* cyc1 = &state.objects[2];
    LdsoObject* cyc2 = &state.objects[3];
    cyc1->used = 1;
    cyc1->initialized = 1;
    cyc1->ref_count = 1;
    cyc1->map_base = 0x800000ULL;
    cyc1->map_end = 0x804000ULL;
    cyc1->fini_fn = (uintptr_t)fini_cyc1_fn;
    cyc1->dep_indices[0] = 3;
    cyc1->dep_count = 1;

    cyc2->used = 1;
    cyc2->initialized = 1;
    cyc2->ref_count = 1;
    cyc2->map_base = 0x900000ULL;
    cyc2->map_end = 0x904000ULL;
    cyc2->fini_fn = (uintptr_t)fini_cyc2_fn;
    cyc2->dep_indices[0] = 2;
    cyc2->dep_count = 1;

    if (ldso_dlclose_state(&state, cyc1) != 0
        || cyc1->used || cyc2->used
        || g_fini_log_len != 8
        || g_fini_log[6] != 50 || g_fini_log[7] != 51
        || g_unmapped_count != 6) {
        ldso_tls_destroy_all(&state);
        return fail("cyclic dlclose should terminate and unload both");
    }

    ldso_tls_destroy_all(&state);
    g_dlclose_test_state = NULL;
    return 0;
}

typedef struct {
    void (*fn)(void*);
    void* arg;
} MockAtexitSlot;

static MockAtexitSlot g_mock_atexit_stack[16];
static size_t g_mock_atexit_count = 0;
static int g_cxa_log[16];
static size_t g_cxa_log_len = 0;
static uint8_t g_fake_plugin_seg[4096];
static uint8_t g_fake_resident_seg[4096];

static int mock_real_cxa_atexit(void (*fn)(void*), void* arg, void* dso) {
    (void)dso;
    if (g_mock_atexit_count >= 16U) return -1;
    g_mock_atexit_stack[g_mock_atexit_count++] = (MockAtexitSlot){ fn, arg };
    return 0;
}

static void mock_cxa_dtor(void* arg) {
    if (g_cxa_log_len < 16U) {
        g_cxa_log[g_cxa_log_len++] = (int)(uintptr_t)arg;
    }
}

static void mock_plugin_fini(void) {
    if (g_cxa_log_len < 16U) {
        g_cxa_log[g_cxa_log_len++] = 999;
    }
}

static LdsoObject* g_dyn_tls_resolve_target = NULL;
static LdsoElf64Sym g_dyn_tls_resolve_sym = {
    .st_info = (STB_GLOBAL << 4) | STT_TLS,
    .st_shndx = 1,
    .st_value = 0x40,
    .st_size = 8,
};

static int mock_dyn_tls_resolve(LdsoState* state, const LdsoObject* requester,
                                const char* name, const LdsoSymVersion* ver,
                                int skip_copy_main,
                                uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                                const LdsoObject** def_obj_out) {
    (void)state;
    (void)requester;
    (void)ver;
    (void)skip_copy_main;
    if (strcmp(name, "dyn_tls_var") == 0 && g_dyn_tls_resolve_target) {
        *addr_out = 0;
        if (sym_out) *sym_out = &g_dyn_tls_resolve_sym;
        if (def_obj_out) *def_obj_out = g_dyn_tls_resolve_target;
        return 0;
    }
    return -1;
}

static int test_dynamic_tlsdesc_atexit_and_security(void) {
    // 1. Dynamic R_AARCH64_TLSDESC on >16 KiB dlopen() module + worker thread.
    static uint8_t big_tls_img[64];
    for (size_t i = 0; i < sizeof(big_tls_img); i++) big_tls_img[i] = (uint8_t)(0x40U + i);

    LdsoState state;
    memset(&state, 0, sizeof(state));
    state.objects[0].used = 1;
    state.objects[0].is_main = 1;
    state.objects[0].global = 1;
    state.objects[0].nodelete = 1;
    state.objects[0].ref_count = 1;
    state.objects[0].obj_gen = ++state.obj_gen_seq;
    state.object_count = 2;
    if (ldso_tls_init(&state) < 0) return fail("dyn tlsdesc tls_init");

    LdsoObject* dyn_obj = &state.objects[1];
    dyn_obj->used = 1;
    dyn_obj->ref_count = 1;
    dyn_obj->obj_gen = ++state.obj_gen_seq;
    dyn_obj->has_tls = 1;
    dyn_obj->tls_init_image = (uintptr_t)big_tls_img;
    dyn_obj->tls_filesz = sizeof(big_tls_img);
    dyn_obj->tls_memsz = 32768U;
    dyn_obj->tls_align = 64U;
    if (ldso_tls_assign_object(&state, dyn_obj) < 0) {
        ldso_tls_destroy_all(&state);
        return fail("dyn tlsdesc assign");
    }

    static const char strtab[] = "\0dyn_tls_var";
    static const LdsoElf64Sym syms[] = {
        { .st_name = 0, .st_info = 0, .st_shndx = SHN_UNDEF, .st_value = 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4) | STT_TLS, .st_shndx = SHN_UNDEF, .st_value = 0 },
    };
    uint64_t tlsdesc_slot[2] = { 0, 0 };
    LdsoElf64Rela relas[1] = {
        {
            .r_offset = (uint64_t)(uintptr_t)tlsdesc_slot,
            .r_info = ((uint64_t)1U << 32) | R_AARCH64_TLSDESC,
            .r_addend = 8,
        },
    };
    dyn_obj->strtab = strtab;
    dyn_obj->strsz = sizeof(strtab);
    dyn_obj->symtab = syms;
    dyn_obj->sym_count = 2U;
    dyn_obj->rela = relas;
    dyn_obj->relasz = sizeof(relas);
    dyn_obj->relaent = sizeof(LdsoElf64Rela);
    add_seg(dyn_obj, tlsdesc_slot, sizeof(tlsdesc_slot),
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);
    g_dyn_tls_resolve_target = dyn_obj;

    if (ldso_relocate_object(&state, dyn_obj, mock_dyn_tls_resolve) < 0) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic R_AARCH64_TLSDESC relocation failed");
    }
    if (tlsdesc_slot[0] != (uint64_t)(uintptr_t)&__ldso_tlsdesc_dynamic
        || tlsdesc_slot[1] == 0U) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic R_AARCH64_TLSDESC should bind __ldso_tlsdesc_dynamic");
    }
    const LdsoTlsDescArg* desc = (const LdsoTlsDescArg*)(uintptr_t)tlsdesc_slot[1];
    if (desc->modid != (size_t)dyn_obj->tls_modid || desc->offset != 0x48U) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic R_AARCH64_TLSDESC descriptor mismatch");
    }
    // Verify worker thread with a small 64-byte TLS block resolves safely into
    // its own dynamic DTV block (never OOB inside fake_worker).
    _Alignas(16) uint8_t fake_worker[64];
    memset(fake_worker, 0, sizeof(fake_worker));
    memset(fake_worker + 32, 0xCC, 32);
    uintptr_t tp_worker = (uintptr_t)&fake_worker[16];
    size_t pair[2] = { desc->modid, desc->offset };
    uint8_t* worker_var = (uint8_t*)ldso_tls_get_addr_for_tp(&state, tp_worker, pair);
    uint8_t* main_var = (uint8_t*)ldso_tls_get_addr_for_tp(&state, state.tls_tp, pair);
    if (!worker_var || !main_var || worker_var == main_var
        || (worker_var >= fake_worker && worker_var < fake_worker + sizeof(fake_worker))) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic TLSDESC worker resolution unsafe or aliased");
    }
    *worker_var = 0x77U;
    if (*main_var != 0U || fake_worker[32] != 0xCCU || fake_worker[63] != 0xCCU) {
        ldso_tls_destroy_all(&state);
        return fail("dynamic TLSDESC main/worker isolation or canary broken");
    }

    // 2. Per-DSO __cxa_atexit finalization on dlclose + exit trampoline no-op.
    g_mock_atexit_count = 0;
    g_cxa_log_len = 0;
    state.real_cxa_atexit = (uintptr_t)&mock_real_cxa_atexit;
    ldso_register_dlfcn_state(&state);

    LdsoObject* plugin = &state.objects[2];
    memset(plugin, 0, sizeof(*plugin));
    plugin->used = 1;
    plugin->initialized = 1;
    plugin->ref_count = 1;
    plugin->obj_gen = ++state.obj_gen_seq;
    plugin->map_base = (uintptr_t)g_fake_plugin_seg;
    plugin->map_end = (uintptr_t)g_fake_plugin_seg + sizeof(g_fake_plugin_seg);
    plugin->fini_fn = (uintptr_t)mock_plugin_fini;
    add_seg(plugin, g_fake_plugin_seg, sizeof(g_fake_plugin_seg),
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);

    LdsoObject* kept = &state.objects[3];
    memset(kept, 0, sizeof(*kept));
    kept->used = 1;
    kept->initialized = 1;
    kept->ref_count = 1;
    kept->obj_gen = ++state.obj_gen_seq;
    add_seg(kept, g_fake_resident_seg, sizeof(g_fake_resident_seg),
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);
    state.object_count = 4;

    if (ldso_cxa_atexit_wrapper(mock_cxa_dtor, (void*)1, &g_fake_plugin_seg[16]) != 0
        || ldso_cxa_atexit_wrapper(mock_cxa_dtor, (void*)2, &g_fake_plugin_seg[32]) != 0
        || ldso_cxa_atexit_wrapper(mock_cxa_dtor, (void*)3, &g_fake_resident_seg[16]) != 0) {
        ldso_register_dlfcn_state(NULL);
        ldso_tls_destroy_all(&state);
        return fail("ldso_cxa_atexit_wrapper registration failed");
    }
    if (ldso_dlclose_state(&state, plugin) != 0) {
        ldso_register_dlfcn_state(NULL);
        ldso_tls_destroy_all(&state);
        return fail("plugin dlclose failed");
    }
    // Plugin destructors must run in LIFO order (2, 1) BEFORE DT_FINI (999).
    if (g_cxa_log_len != 3
        || g_cxa_log[0] != 2 || g_cxa_log[1] != 1 || g_cxa_log[2] != 999) {
        ldso_register_dlfcn_state(NULL);
        ldso_tls_destroy_all(&state);
        return fail("dlclose __cxa_atexit LIFO/fini ordering mismatch");
    }
    // Simulate process exit() invoking every registered trampoline in LIFO order:
    // closed plugin entries (2, 1) must be no-ops; kept DSO entry (3) must run once.
    for (size_t i = g_mock_atexit_count; i-- > 0;) {
        g_mock_atexit_stack[i].fn(g_mock_atexit_stack[i].arg);
    }
    if (g_cxa_log_len != 4 || g_cxa_log[3] != 3) {
        ldso_register_dlfcn_state(NULL);
        ldso_tls_destroy_all(&state);
        return fail("exit trampoline must skip closed DSO and run live DSO once");
    }
    ldso_register_dlfcn_state(NULL);

    // 3. Transitive RTLD_GLOBAL promotion.
    LdsoObject* local_root = &state.objects[4];
    LdsoObject* local_dep = &state.objects[5];
    memset(local_root, 0, sizeof(*local_root));
    memset(local_dep, 0, sizeof(*local_dep));
    local_root->used = 1;
    local_root->global = 0;
    local_root->dep_indices[0] = 5;
    local_root->dep_count = 1;
    local_dep->used = 1;
    local_dep->global = 0;
    state.object_count = 6;
    ldso_promote_global(&state, local_root);
    if (!local_root->global || !local_dep->global) {
        ldso_tls_destroy_all(&state);
        return fail("ldso_promote_global must promote transitive deps");
    }

    // 4. Secure-mode LD_* environment variable scrubbing predicate.
    if (!ldso_is_secure_scrubbed_env("LD_LIBRARY_PATH=/tmp", 20U)
        || !ldso_is_secure_scrubbed_env("LD_PRELOAD=/tmp/evil.so", 23U)
        || !ldso_is_secure_scrubbed_env("LD_AUDIT=libx.so", 16U)
        || ldso_is_secure_scrubbed_env("PATH=/bin", 9U)
        || ldso_is_secure_scrubbed_env("LD_NO_EQUALS", 12U)) {
        ldso_tls_destroy_all(&state);
        return fail("ldso_is_secure_scrubbed_env classification error");
    }

    ldso_atexit_destroy_all(&state);
    ldso_tls_destroy_all(&state);
    return 0;
}

static int mock_preload_record(LdsoState* state, const char* name, void* ctx) {
    (void)state;
    char (*out)[LDSO_PATH_MAX] = (char (*)[LDSO_PATH_MAX])ctx;
    size_t idx = 0;
    while (idx < 8U && out[idx][0] != '\0') idx++;
    if (idx >= 8U) return -1;
    ld_strlcpy(out[idx], name, LDSO_PATH_MAX);
    return 0;
}

static uint64_t g_ifunc_seen_hwcap = 0ULL;

static uintptr_t mock_ifunc_hwcap_resolver(uint64_t hwcap) {
    g_ifunc_seen_hwcap = hwcap;
    return 0xAABBCCDD00000000ULL | (hwcap & 0xFFFFFFFFULL);
}

static int mock_path_exists(const char* path, void* ctx) {
    const char* const* allowed = (const char* const*)ctx;
    for (size_t i = 0; allowed && allowed[i]; i++) {
        if (strcmp(path, allowed[i]) == 0) return 1;
    }
    return 0;
}

static int test_ld_preload_weak_rtld_next_and_glob_dat(void) {
    // 1. LD_PRELOAD parser: space/tab/colon separation + secure-mode skip.
    LdsoState state;
    memset(&state, 0, sizeof(state));
    char captured[8][LDSO_PATH_MAX];
    memset(captured, 0, sizeof(captured));
    int n = ldso_foreach_preload_entry(
        &state, " :/lib/liba.so::/usr/lib/libb.so \t libshim.so : ",
        mock_preload_record, captured);
    if (n != 3 || strcmp(captured[0], "/lib/liba.so") != 0
        || strcmp(captured[1], "/usr/lib/libb.so") != 0
        || strcmp(captured[2], "libshim.so") != 0) {
        return fail("LD_PRELOAD space/colon parsing mismatch");
    }
    memset(captured, 0, sizeof(captured));
    state.secure = 1;
    n = ldso_foreach_preload_entry(&state, "/lib/evil.so:libx.so",
                                   mock_preload_record, captured);
    if (n != 0 || captured[0][0] != '\0') {
        return fail("LD_PRELOAD must be skipped when state->secure != 0");
    }
    state.secure = 0;

    // 2. Interposition (preload slot 1 before DT_NEEDED slot 2) + STB_WEAK vs
    //    STB_GLOBAL precedence across global scope, RTLD_NEXT, and handle BFS.
    // strtab: 1="malloc", 8="hook", 13="only_weak", 23="both_strong", 35="local_fn"
    static const char strtab[] =
        "\0malloc\0hook\0only_weak\0both_strong\0local_fn";
    static const LdsoElf64Sym syms_main[] = {
        { 0 },
        { .st_name = 8,  .st_info = (STB_WEAK << 4),   .st_shndx = 1, .st_value = 0x100 },
        { .st_name = 13, .st_info = (STB_WEAK << 4),   .st_shndx = 1, .st_value = 0x200 },
        { .st_name = 23, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x300 },
    };
    static const uint32_t sysv_main[2 + 1 + 4] = { 1, 4, 1, 0, 2, 3, 0 };

    static const LdsoElf64Sym syms_preload[] = {
        { 0 },
        { .st_name = 1,  .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x110 },
        { .st_name = 13, .st_info = (STB_WEAK << 4),   .st_shndx = 1, .st_value = 0x210 },
    };
    static const uint32_t sysv_preload[2 + 1 + 3] = { 1, 3, 1, 0, 2, 0 };

    static const LdsoElf64Sym syms_libc[] = {
        { 0 },
        { .st_name = 1,  .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x120 },
        { .st_name = 8,  .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x220 },
        { .st_name = 23, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x320 },
    };
    static const uint32_t sysv_libc[2 + 1 + 4] = { 1, 4, 1, 0, 2, 3, 0 };

    static const LdsoElf64Sym syms_plugin[] = {
        { 0 },
        { .st_name = 8,  .st_info = (STB_WEAK << 4),   .st_shndx = 1, .st_value = 0x130 },
        { .st_name = 35, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x230 },
    };
    static const uint32_t sysv_plugin[2 + 1 + 3] = { 1, 3, 1, 0, 2, 0 };

    static const LdsoElf64Sym syms_local_dep[] = {
        { 0 },
        { .st_name = 8,  .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x140 },
        { .st_name = 35, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x240 },
    };
    static const uint32_t sysv_local_dep[2 + 1 + 3] = { 1, 3, 1, 0, 2, 0 };

    static uint8_t code_main[64];
    static uint8_t code_preload[64];
    static uint8_t code_libc[64];
    static uint8_t code_plugin[64];
    static uint8_t code_local_dep[64];

    memset(&state, 0, sizeof(state));
    state.object_count = 5;

    LdsoObject* obj_main = &state.objects[0];
    obj_main->used = 1;
    obj_main->is_main = 1;
    obj_main->global = 1;
    obj_main->load_bias = 0x10000ULL;
    obj_main->strtab = strtab;
    obj_main->strsz = sizeof(strtab);
    obj_main->symtab = syms_main;
    obj_main->sym_count = 4;
    obj_main->sysv_hash = sysv_main;
    add_seg(obj_main, code_main, sizeof(code_main), LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);

    LdsoObject* obj_preload = &state.objects[1];
    obj_preload->used = 1;
    obj_preload->global = 1;
    obj_preload->load_bias = 0x20000ULL;
    obj_preload->strtab = strtab;
    obj_preload->strsz = sizeof(strtab);
    obj_preload->symtab = syms_preload;
    obj_preload->sym_count = 3;
    obj_preload->sysv_hash = sysv_preload;
    add_seg(obj_preload, code_preload, sizeof(code_preload), LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);

    LdsoObject* obj_libc = &state.objects[2];
    obj_libc->used = 1;
    obj_libc->global = 1;
    obj_libc->load_bias = 0x30000ULL;
    obj_libc->strtab = strtab;
    obj_libc->strsz = sizeof(strtab);
    obj_libc->symtab = syms_libc;
    obj_libc->sym_count = 4;
    obj_libc->sysv_hash = sysv_libc;
    add_seg(obj_libc, code_libc, sizeof(code_libc), LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);

    LdsoObject* obj_plugin = &state.objects[3];
    obj_plugin->used = 1;
    obj_plugin->global = 0; // RTLD_LOCAL
    obj_plugin->load_bias = 0x40000ULL;
    obj_plugin->strtab = strtab;
    obj_plugin->strsz = sizeof(strtab);
    obj_plugin->symtab = syms_plugin;
    obj_plugin->sym_count = 3;
    obj_plugin->sysv_hash = sysv_plugin;
    obj_plugin->dep_indices[0] = 4;
    obj_plugin->dep_count = 1;
    add_seg(obj_plugin, code_plugin, sizeof(code_plugin), LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);

    LdsoObject* obj_local_dep = &state.objects[4];
    obj_local_dep->used = 1;
    obj_local_dep->global = 0; // RTLD_LOCAL dependency of obj_plugin
    obj_local_dep->load_bias = 0x50000ULL;
    obj_local_dep->strtab = strtab;
    obj_local_dep->strsz = sizeof(strtab);
    obj_local_dep->symtab = syms_local_dep;
    obj_local_dep->sym_count = 3;
    obj_local_dep->sysv_hash = sysv_local_dep;
    add_seg(obj_local_dep, code_local_dep, sizeof(code_local_dep), LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);

    uint64_t addr = 0;
    // LD_PRELOAD interposes libc's malloc.
    if (ldso_resolve_symbol(&state, obj_main, "malloc", 0, &addr, NULL, NULL) != 0
        || addr != 0x20110ULL) {
        return fail("LD_PRELOAD global interposition failed");
    }
    // RTLD_NEXT from preload reaches underlying libc malloc.
    void* next_malloc = ldso_dlsym_state(
        &state, RTLD_NEXT, "malloc", NULL, (uintptr_t)&code_preload[8]);
    if ((uintptr_t)next_malloc != 0x30120ULL) {
        return fail("RTLD_NEXT from LD_PRELOAD failed to reach libc");
    }
    // STB_GLOBAL in later object overrides STB_WEAK in earlier object.
    if (ldso_resolve_symbol(&state, obj_main, "hook", 0, &addr, NULL, NULL) != 0
        || addr != 0x30220ULL) {
        return fail("STB_GLOBAL must override earlier STB_WEAK");
    }
    // When only STB_WEAK symbols exist, first match wins.
    if (ldso_resolve_symbol(&state, obj_main, "only_weak", 0, &addr, NULL, NULL) != 0
        || addr != 0x10200ULL) {
        return fail("first STB_WEAK should win when no STB_GLOBAL exists");
    }
    // When multiple STB_GLOBAL symbols exist, first strong wins.
    if (ldso_resolve_symbol(&state, obj_main, "both_strong", 0, &addr, NULL, NULL) != 0
        || addr != 0x10300ULL) {
        return fail("first STB_GLOBAL should win");
    }
    // Handle BFS dlsym(plugin, "hook"): dep's STB_GLOBAL must override plugin's STB_WEAK.
    void* h_hook = ldso_dlsym_state(&state, obj_plugin, "hook", NULL, 0);
    if ((uintptr_t)h_hook != 0x50140ULL) {
        return fail("handle dlsym must prefer dep STB_GLOBAL over root STB_WEAK");
    }
    // RTLD_NEXT from RTLD_LOCAL plugin must see its RTLD_LOCAL dependency.
    void* next_local = ldso_dlsym_state(
        &state, RTLD_NEXT, "local_fn", NULL, (uintptr_t)&code_plugin[8]);
    if ((uintptr_t)next_local != 0x50240ULL) {
        return fail("RTLD_NEXT from RTLD_LOCAL plugin missed local dependency");
    }

    // 3. R_AARCH64_GLOB_DAT and R_AARCH64_JUMP_SLOT addend (S + A) + IFUNC hwcap.
    static const char r_strtab[] = "\0ext_fn";
    static const LdsoElf64Sym r_syms[] = {
        { 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = SHN_UNDEF },
    };
    uint64_t slots[4] = { 0, 0, 0, 0 };
    LdsoElf64Rela relas[3] = {
        { .r_offset = (uint64_t)(uintptr_t)&slots[0],
          .r_info = ((uint64_t)1U << 32) | R_AARCH64_GLOB_DAT,
          .r_addend = 0x28 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[1],
          .r_info = ((uint64_t)1U << 32) | R_AARCH64_GLOB_DAT,
          .r_addend = -0x10 },
        { .r_offset = (uint64_t)(uintptr_t)&slots[3],
          .r_info = R_AARCH64_IRELATIVE,
          .r_addend = (int64_t)(uintptr_t)mock_ifunc_hwcap_resolver },
    };
    LdsoElf64Rela jmp[1] = {
        { .r_offset = (uint64_t)(uintptr_t)&slots[2],
          .r_info = ((uint64_t)1U << 32) | R_AARCH64_JUMP_SLOT,
          .r_addend = 0x18 },
    };
    LdsoState rstate;
    memset(&rstate, 0, sizeof(rstate));
    rstate.aux_hwcap = LDSO_HWCAP_FP | LDSO_HWCAP_ASIMD | LDSO_HWCAP_CRC32;
    LdsoObject* robj = &rstate.objects[0];
    robj->used = 1;
    robj->strtab = r_strtab;
    robj->strsz = sizeof(r_strtab);
    robj->symtab = r_syms;
    robj->sym_count = 2;
    robj->rela = relas;
    robj->relasz = sizeof(relas);
    robj->relaent = sizeof(LdsoElf64Rela);
    robj->jmprel = jmp;
    robj->pltrelsz = sizeof(jmp);
    add_seg(robj, slots, sizeof(slots), LDSO_SEG_PROT_R | LDSO_SEG_PROT_W);
    add_seg(robj, (const void*)(uintptr_t)mock_ifunc_hwcap_resolver, 64U,
            LDSO_SEG_PROT_R | LDSO_SEG_PROT_X);
    g_ifunc_seen_hwcap = 0ULL;
    if (ldso_relocate_object(&rstate, robj, mock_resolve) < 0) {
        return fail("GLOB_DAT/JUMP_SLOT +A relocation failed");
    }
    if (slots[0] != 0x44556677ULL + 0x28ULL
        || slots[1] != 0x44556677ULL - 0x10ULL
        || slots[2] != 0x44556677ULL + 0x18ULL
        || g_ifunc_seen_hwcap != rstate.aux_hwcap
        || slots[3] != (0xAABBCCDD00000000ULL | rstate.aux_hwcap)) {
        return fail("GLOB_DAT/JUMP_SLOT addend or IFUNC hwcap mismatch");
    }
    return 0;
}

static int test_origin_auxv_dlinfo_and_dlvsym(void) {
    // 1. $ORIGIN resolution when argv[0] lacks '/' (PATH lookup + relative cwd).
    static const char* const fake_fs[] = {
        "/usr/local/bin/mytool",
        "/usr/bin/sectool",
        NULL,
    };
    char resolved[LDSO_PATH_MAX];
    char expanded[LDSO_PATH_MAX];
    if (ldso_resolve_exec_path("mytool", "/home/user",
                               "/opt/none:/usr/local/bin:/bin", 0,
                               mock_path_exists, (void*)fake_fs,
                               resolved, sizeof(resolved)) != 0
        || strcmp(resolved, "/usr/local/bin/mytool") != 0) {
        return fail("PATH resolution for bare argv[0] failed");
    }
    const char* rp = "$ORIGIN/../lib";
    if (ldso_expand_rpath_entry(rp, strlen(rp), resolved, 0,
                                expanded, sizeof(expanded)) != 0
        || strcmp(expanded, "/usr/local/bin/../lib") != 0) {
        return fail("$ORIGIN expansion from PATH-resolved executable failed");
    }
    if (ldso_resolve_exec_path("./sub/app", "/opt/pkg", NULL, 0,
                               NULL, NULL, resolved, sizeof(resolved)) != 0
        || strcmp(resolved, "/opt/pkg/sub/app") != 0) {
        return fail("relative argv[0] cwd join failed");
    }
    // Secure mode ignores relative PATH entries but still resolves absolute PATH.
    if (ldso_resolve_exec_path("sectool", "/tmp", ".:rel/bin:/usr/bin", 1,
                               mock_path_exists, (void*)fake_fs,
                               resolved, sizeof(resolved)) != 0
        || strcmp(resolved, "/usr/bin/sectool") != 0) {
        return fail("secure-mode PATH resolution failed");
    }

    // 2. Populate auxv (AT_PHDR, AT_PHENT, AT_PHNUM, AT_BASE, AT_ENTRY,
    //    AT_HWCAP, AT_EXECFN, AT_RANDOM) and verify every tag.
    static LdsoElf64Phdr fake_phdrs[2];
    static const char v_strtab[] = "\0foo\0VERS_1.0\0VERS_2.0";
    static const LdsoElf64Sym v_syms[] = {
        { 0 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x100 },
        { .st_name = 1, .st_info = (STB_GLOBAL << 4), .st_shndx = 1, .st_value = 0x200 },
    };
    static const uint16_t v_versym[] = {
        0,
        (uint16_t)(2U | VER_NDX_HIDDEN),
        3U,
    };
    typedef struct {
        LdsoElf64Verdef vd;
        LdsoElf64Verdaux vda;
    } VDefPair;
    VDefPair vdefs[2];
    memset(vdefs, 0, sizeof(vdefs));
    vdefs[0].vd = (LdsoElf64Verdef){
        .vd_version = VER_DEF_CURRENT, .vd_ndx = 2, .vd_cnt = 1,
        .vd_hash = ldso_sysv_hash("VERS_1.0"),
        .vd_aux = (uint32_t)sizeof(LdsoElf64Verdef),
        .vd_next = (uint32_t)sizeof(VDefPair),
    };
    vdefs[0].vda = (LdsoElf64Verdaux){ .vda_name = 5, .vda_next = 0 };
    vdefs[1].vd = (LdsoElf64Verdef){
        .vd_version = VER_DEF_CURRENT, .vd_ndx = 3, .vd_cnt = 1,
        .vd_hash = ldso_sysv_hash("VERS_2.0"),
        .vd_aux = (uint32_t)sizeof(LdsoElf64Verdef),
        .vd_next = 0,
    };
    vdefs[1].vda = (LdsoElf64Verdaux){ .vda_name = 14, .vda_next = 0 };
    uint32_t v_sysv[2 + 1 + 3] = { 1, 3, 1, 0, 2, 0 };
    static const LdsoElf64Dyn fake_dyn[1] = { { .d_tag = DT_NULL } };
    static const uint8_t tls_img[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    LdsoState state;
    memset(&state, 0, sizeof(state));
    state.object_count = 3;

    LdsoObject* main_obj = &state.objects[0];
    main_obj->used = 1;
    main_obj->is_main = 1;
    main_obj->global = 1;
    main_obj->load_bias = 0x100000ULL;
    main_obj->entry = 0x101234ULL;
    main_obj->phdr = fake_phdrs;
    main_obj->phnum = 2;
    main_obj->dyn = fake_dyn;
    ld_strlcpy(main_obj->path, "/usr/local/bin/mytool", sizeof(main_obj->path));

    LdsoObject* ldso_obj = &state.objects[1];
    ldso_obj->used = 1;
    ldso_obj->is_ldso = 1;
    ldso_obj->global = 1;
    ldso_obj->load_bias = 0x200000ULL;
    ld_strlcpy(ldso_obj->path, "/lib/ld-silt.so.1", sizeof(ldso_obj->path));

    LdsoObject* ver_obj = &state.objects[2];
    ver_obj->used = 1;
    ver_obj->global = 1;
    ver_obj->load_bias = 0x50000ULL;
    ver_obj->dyn = fake_dyn;
    ver_obj->strtab = v_strtab;
    ver_obj->strsz = sizeof(v_strtab);
    ver_obj->symtab = v_syms;
    ver_obj->sym_count = 3;
    ver_obj->sysv_hash = v_sysv;
    ver_obj->versym = v_versym;
    ver_obj->verdef = &vdefs[0].vd;
    ver_obj->verdef_num = 2;
    ver_obj->has_tls = 1;
    ver_obj->tls_init_image = (uintptr_t)tls_img;
    ver_obj->tls_filesz = sizeof(tls_img);
    ver_obj->tls_memsz = 32;
    ver_obj->tls_align = 16;
    ld_strlcpy(ver_obj->path, "/usr/lib/libver.so.1", sizeof(ver_obj->path));

    if (ldso_tls_init(&state) < 0) return fail("dlinfo tls_init");
    ldso_populate_auxv(&state, 1000, 1000, 100, 100, "mytool");

    int saw_phdr = 0, saw_phent = 0, saw_phnum = 0, saw_entry = 0;
    int saw_base = 0, saw_hwcap = 0, saw_execfn = 0;
    for (size_t i = 0; state.auxv[i * 2U] != AT_NULL; i++) {
        uintptr_t tag = state.auxv[i * 2U];
        uintptr_t val = state.auxv[i * 2U + 1U];
        if (tag == AT_PHDR && val == (uintptr_t)fake_phdrs) saw_phdr = 1;
        if (tag == AT_PHENT && val == sizeof(LdsoElf64Phdr)) saw_phent = 1;
        if (tag == AT_PHNUM && val == 2U) saw_phnum = 1;
        if (tag == AT_ENTRY && val == 0x101234ULL) saw_entry = 1;
        if (tag == AT_BASE && val == 0x200000ULL) saw_base = 1;
        if (tag == AT_HWCAP && (val & (LDSO_HWCAP_FP | LDSO_HWCAP_ASIMD))
                                == (LDSO_HWCAP_FP | LDSO_HWCAP_ASIMD)) {
            saw_hwcap = 1;
        }
        if (tag == AT_EXECFN
            && strcmp((const char*)val, "/usr/local/bin/mytool") == 0) {
            saw_execfn = 1;
        }
    }
    if (!saw_phdr || !saw_phent || !saw_phnum || !saw_entry
        || !saw_base || !saw_hwcap || !saw_execfn) {
        ldso_tls_destroy_all(&state);
        return fail("auxv missing AT_PHDR/AT_PHENT/AT_PHNUM/AT_ENTRY/AT_BASE/AT_HWCAP/AT_EXECFN");
    }

    // 3. dlinfo(): RTLD_DI_LINKMAP, RTLD_DI_ORIGIN, RTLD_DI_LMID,
    //    RTLD_DI_TLS_MODID, RTLD_DI_TLS_DATA, and invalid-request rejection.
    LdsoLinkMap* lm = NULL;
    if (ldso_dlinfo_state(&state, ver_obj, RTLD_DI_LINKMAP, &lm) != 0
        || !lm || lm->l_addr != 0x50000ULL
        || strcmp(lm->l_name, "/usr/lib/libver.so.1") != 0
        || lm->l_ld != fake_dyn || !lm->l_prev
        || lm->l_prev->l_addr != 0x200000ULL
        || !lm->l_prev->l_prev
        || strcmp(lm->l_prev->l_prev->l_name, "") != 0) {
        ldso_tls_destroy_all(&state);
        return fail("dlinfo RTLD_DI_LINKMAP mismatch");
    }
    char origin_buf[LDSO_PATH_MAX];
    if (ldso_dlinfo_state(&state, ver_obj, RTLD_DI_ORIGIN, origin_buf) != 0
        || strcmp(origin_buf, "/usr/lib") != 0) {
        ldso_tls_destroy_all(&state);
        return fail("dlinfo RTLD_DI_ORIGIN mismatch");
    }
    long lmid = -1L;
    if (ldso_dlinfo_state(&state, ver_obj, RTLD_DI_LMID, &lmid) != 0 || lmid != 0L) {
        ldso_tls_destroy_all(&state);
        return fail("dlinfo RTLD_DI_LMID mismatch");
    }
    size_t modid = 0;
    void* tls_data = NULL;
    if (ldso_dlinfo_state(&state, ver_obj, RTLD_DI_TLS_MODID, &modid) != 0
        || modid != (size_t)ver_obj->tls_modid
        || ldso_dlinfo_state(&state, ver_obj, RTLD_DI_TLS_DATA, &tls_data) != 0
        || tls_data != (void*)(state.tls_tp + ver_obj->tls_offset)) {
        ldso_tls_destroy_all(&state);
        return fail("dlinfo RTLD_DI_TLS_MODID/TLS_DATA mismatch");
    }
    if (ldso_dlinfo_state(&state, NULL, RTLD_DI_LINKMAP, &lm) == 0
        || ldso_dlinfo_state(&state, ver_obj, 999, &lm) == 0) {
        ldso_tls_destroy_all(&state);
        return fail("dlinfo should reject NULL handle and unknown request");
    }

    // 4. dlvsym(): explicit hidden legacy version, default version, missing
    //    version, stack-allocated version string (ASan check).
    char stack_ver1[16];
    char stack_ver2[16];
    strcpy(stack_ver1, "VERS_1.0");
    strcpy(stack_ver2, "VERS_2.0");
    void* v1 = ldso_dlsym_state(&state, RTLD_DEFAULT, "foo", stack_ver1, 0);
    void* v2 = ldso_dlsym_state(&state, RTLD_DEFAULT, "foo", stack_ver2, 0);
    void* vdef = ldso_dlsym_state(&state, ver_obj, "foo", NULL, 0);
    void* vh1 = ldso_dlsym_state(&state, ver_obj, "foo", stack_ver1, 0);
    void* vbad = ldso_dlsym_state(&state, RTLD_DEFAULT, "foo", "VERS_9.9", 0);
    if ((uintptr_t)v1 != 0x50100ULL || (uintptr_t)v2 != 0x50200ULL
        || (uintptr_t)vdef != 0x50200ULL || (uintptr_t)vh1 != 0x50100ULL
        || vbad != NULL) {
        ldso_tls_destroy_all(&state);
        return fail("dlvsym versioned lookup mismatch");
    }

    ldso_tls_destroy_all(&state);
    return 0;
}

int main(void) {
    if (test_hashes_and_lookup() != 0) return 1;
    if (test_relocations_and_dynamic() != 0) return 1;
    if (test_tls_phdr_and_relocs() != 0) return 1;
    if (test_hashed_lookup_reuse_and_cycles() != 0) return 1;
    if (test_auxv_rpath_canon_and_lock() != 0) return 1;
    if (test_symbol_versioning() != 0) return 1;
    if (test_dynamic_tls_dtv() != 0) return 1;
    if (test_dlclose_deps_and_cleanup() != 0) return 1;
    if (test_dynamic_tlsdesc_atexit_and_security() != 0) return 1;
    if (test_ld_preload_weak_rtld_next_and_glob_dat() != 0) return 1;
    if (test_origin_auxv_dlinfo_and_dlvsym() != 0) return 1;
    puts("ldso_core_test: PASS");
    return 0;
}
