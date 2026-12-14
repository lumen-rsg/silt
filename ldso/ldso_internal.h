#pragma once

#include <stddef.h>
#include <stdint.h>

#define LDSO_PAGE_SIZE 4096U
#define LDSO_MAX_OBJECTS 256U
#define LDSO_MAX_NEEDED 64U
#define LDSO_MAX_SEGMENTS 8U
#define LDSO_NAME_MAX 256U
#define LDSO_PATH_MAX 256U
#define LDSO_SYM_CACHE_SETS 2048U
#define LDSO_SYM_CACHE_WAYS 2U

#define ELFMAG0 0x7FU
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'
#define ELFCLASS64 2U
#define ELFDATA2LSB 1U
#define EV_CURRENT 1U
#define ET_DYN 3U
#define EM_AARCH64 183U

#define PT_LOAD 1U
#define PT_DYNAMIC 2U
#define PT_INTERP 3U
#define PT_PHDR 6U
#define PT_TLS 7U
#define PT_GNU_RELRO 0x6474E552U

#define PF_X 1U
#define PF_W 2U
#define PF_R 4U

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_SONAME 14
#define DT_RPATH 15
#define DT_SYMBOLIC 16
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_RUNPATH 29
#define DT_GNU_HASH 0x6FFFFEF5U

#define STB_LOCAL 0U
#define STB_GLOBAL 1U
#define STB_WEAK 2U
#define STT_TLS 6U
#define SHN_UNDEF 0U

#define ELF64_ST_BIND(info) ((uint8_t)((info) >> 4))
#define ELF64_ST_TYPE(info) ((uint8_t)((info) & 0xFU))
#define ELF64_R_SYM(info) ((uint32_t)((info) >> 32))
#define ELF64_R_TYPE(info) ((uint32_t)(info))

#define R_AARCH64_NONE 0U
#define R_AARCH64_ABS64 257U
#define R_AARCH64_COPY 1024U
#define R_AARCH64_GLOB_DAT 1025U
#define R_AARCH64_JUMP_SLOT 1026U
#define R_AARCH64_RELATIVE 1027U
#define R_AARCH64_TLS_DTPMOD 1028U
#define R_AARCH64_TLS_DTPREL 1029U
#define R_AARCH64_TLS_TPREL 1030U
#define R_AARCH64_TLSDESC 1031U

#define LDSO_TLS_HEADROOM 1024U
#define LDSO_TLS_GAP_ABOVE_TP 16U
#define LDSO_TLS_SURPLUS 16384U

#define LDSO_MAIN_STACK_SIZE (4U * 1024U * 1024U)
#define LDSO_MAIN_STACK_GUARD LDSO_PAGE_SIZE

typedef struct {
    uintptr_t entry;
    uintptr_t stack_top;
} LdsoStartTarget;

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
} LdsoElf64Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} LdsoElf64Phdr;

typedef struct {
    int64_t d_tag;
    union {
        uint64_t d_val;
        uint64_t d_ptr;
    } d_un;
} LdsoElf64Dyn;

typedef struct {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} LdsoElf64Sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
} LdsoElf64Rela;

typedef struct {
    uintptr_t start;
    size_t len;
} LdsoSegment;

typedef struct {
    int used;
    int is_main;
    int is_ldso;
    int global;
    int relocated;
    int initialized;
    int relro_protected;
    uint32_t ref_count;
    char path[LDSO_PATH_MAX];
    char soname[LDSO_NAME_MAX];
    uintptr_t load_bias;
    uintptr_t entry;
    const LdsoElf64Phdr* phdr;
    uint16_t phnum;
    LdsoSegment segments[LDSO_MAX_SEGMENTS];
    size_t segment_count;
    const LdsoElf64Dyn* dyn;
    const char* strtab;
    size_t strsz;
    const LdsoElf64Sym* symtab;
    const LdsoElf64Rela* rela;
    size_t relasz;
    size_t relaent;
    const LdsoElf64Rela* jmprel;
    size_t pltrelsz;
    const uint32_t* gnu_hash;
    const uint32_t* sysv_hash;
    const uintptr_t* init_array;
    size_t init_arraysz;
    const uintptr_t* fini_array;
    size_t fini_arraysz;
    uintptr_t relro_start;
    size_t relro_size;
    const char* runpath;
    const char* needed[LDSO_MAX_NEEDED];
    size_t needed_count;
    int has_tls;
    uintptr_t tls_init_image;
    size_t tls_filesz;
    size_t tls_memsz;
    size_t tls_align;
    uint64_t tls_modid;
    size_t tls_offset;
} LdsoObject;

typedef struct {
    uint32_t generation;
    uint32_t hash;
    const char* name;
    uint64_t addr;
    const LdsoElf64Sym* sym;
    const LdsoObject* def_obj;
} LdsoSymCacheEntry;

typedef struct {
    LdsoObject objects[LDSO_MAX_OBJECTS];
    size_t object_count;
    uint32_t fs_root;
    uint32_t console;
    char ld_library_path[LDSO_PATH_MAX];
    char dlerror_buf[128];
    int dlerror_pending;
    uintptr_t tls_block_base;
    size_t tls_block_size;
    uintptr_t tls_tp;
    size_t tls_used_above_tp;
    size_t tls_cap_above_tp;
    uint64_t tls_next_modid;
    uint32_t resolve_generation;
    const LdsoObject* closure_requester;
    uint32_t closure_generation;
    uint8_t closure_mask[LDSO_MAX_OBJECTS];
    LdsoSymCacheEntry sym_cache[LDSO_SYM_CACHE_SETS][LDSO_SYM_CACHE_WAYS];
} LdsoState;

typedef int (*LdsoResolveFn)(LdsoState* state, const LdsoObject* requester,
                             const char* name, int skip_copy_main,
                             uint64_t* addr_out,
                             const LdsoElf64Sym** sym_out,
                             const LdsoObject** def_obj_out);

size_t ld_strlen(const char* s);
int ld_strcmp(const char* a, const char* b);
int ld_strncmp(const char* a, const char* b, size_t n);
void* ld_memcpy(void* dst, const void* src, size_t n);
void* ld_memset(void* dst, int c, size_t n);
const char* ld_strchr(const char* s, int c);
void ld_strlcpy(char* dst, const char* src, size_t cap);
const char* ld_basename(const char* path);
void ld_set_error(LdsoState* state, const char* prefix, const char* detail);
void ld_console_write(uint32_t console, const char* msg);
__attribute__((noreturn)) void ld_die(uint32_t console, const char* msg);

uint32_t ldso_gnu_hash(const char* name);
uint32_t ldso_sysv_hash(const char* name);
int ldso_lookup_in_object(const LdsoObject* obj, const char* name,
                          uint64_t* addr_out,
                          const LdsoElf64Sym** sym_out);
int ldso_lookup_in_object_hashed(const LdsoObject* obj, const char* name,
                                 uint32_t gnu_hash,
                                 int* sysv_ready, uint32_t* sysv_hash,
                                 uint64_t* addr_out,
                                 const LdsoElf64Sym** sym_out);
void ldso_invalidate_resolve_cache(LdsoState* state);

int ldso_parse_dynamic(LdsoObject* obj, uintptr_t base,
                       const LdsoElf64Dyn* dyn);
int ldso_parse_phdrs(LdsoObject* obj, uintptr_t base,
                     const LdsoElf64Phdr* phdrs, uint16_t phnum);

void ldso_self_relocate(uintptr_t base, const LdsoElf64Dyn* dyn);
int ldso_relocate_object(LdsoState* state, LdsoObject* obj,
                         LdsoResolveFn resolve);

int ldso_open_vmo(LdsoState* state, const char* path, uint32_t* vmo_out);
int ldso_map_vmo(LdsoState* state, uint32_t vmo, const char* path,
                 LdsoObject* out);
void ldso_unmap_object(LdsoObject* obj);
int ldso_protect_relro(const LdsoObject* obj);

LdsoObject* ldso_find_loaded(LdsoState* state, const char* name);
int ldso_resolve_symbol(LdsoState* state, const LdsoObject* requester,
                        const char* name, int skip_copy_main,
                        uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                        const LdsoObject** def_obj_out);
int ldso_load_library(LdsoState* state, const char* name,
                      const char* runpath, int global, LdsoObject** out);
int ldso_relocate_and_protect_from(LdsoState* state, size_t first_index);

int ldso_tls_init(LdsoState* state);
int ldso_tls_assign_object(LdsoState* state, LdsoObject* obj);
void ldso_arch_set_tp(uintptr_t tp);
uintptr_t ldso_arch_get_tp(void);
void __ldso_tlsdesc_static(void);

void ldso_run_init_arrays(LdsoState* state, size_t first_index);
void ldso_run_fini_array(LdsoObject* obj);
void ldso_register_dlfcn_state(LdsoState* state);
LdsoState* ldso_get_dlfcn_state(void);
