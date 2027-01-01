#pragma once

#include <stddef.h>
#include <stdint.h>

#define LDSO_PAGE_SIZE 4096U
#define LDSO_MAX_OBJECTS 256U
#define LDSO_MAX_NEEDED 64U
#define LDSO_MAX_SEGMENTS 16U
#define LDSO_NAME_MAX 256U
#define LDSO_PATH_MAX 256U
#define LDSO_ENV_MAX 1024U
#define LDSO_AUXV_MAX_PAIRS 20U
#define LDSO_SYM_CACHE_SETS 2048U
#define LDSO_SYM_CACHE_WAYS 2U
#define LDSO_DLERROR_SLOTS 32U
#define LDSO_DLERROR_BUF_SIZE 128U

#if defined(__has_attribute)
#if __has_attribute(no_stack_protector)
#define LDSO_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#else
#define LDSO_NO_STACK_PROTECTOR
#endif
#else
#define LDSO_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#endif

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

#define LDSO_SEG_PROT_R (1U << 0)
#define LDSO_SEG_PROT_W (1U << 1)
#define LDSO_SEG_PROT_X (1U << 2)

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
#define DT_INIT 12
#define DT_FINI 13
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
#define DT_VERSYM 0x6FFFFFF0U
#define DT_FLAGS_1 0x6FFFFFFBU
#define DT_VERDEF 0x6FFFFFFCU
#define DT_VERDEFNUM 0x6FFFFFFDU
#define DT_VERNEED 0x6FFFFFFEU
#define DT_VERNEEDNUM 0x6FFFFFFFU

#define DF_1_NODELETE 0x00000008U

#ifndef RTLD_NODELETE
#define RTLD_NODELETE 0x1000
#endif
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void*)0)
#endif
#ifndef RTLD_NEXT
#define RTLD_NEXT ((void*)-1)
#endif

#ifndef RTLD_DI_LMID
#define RTLD_DI_LMID 1
#endif
#ifndef RTLD_DI_LINKMAP
#define RTLD_DI_LINKMAP 2
#endif
#ifndef RTLD_DI_ORIGIN
#define RTLD_DI_ORIGIN 6
#endif
#ifndef RTLD_DI_TLS_MODID
#define RTLD_DI_TLS_MODID 9
#endif
#ifndef RTLD_DI_TLS_DATA
#define RTLD_DI_TLS_DATA 10
#endif

#define VER_NDX_LOCAL 0U
#define VER_NDX_GLOBAL 1U
#define VER_NDX_HIDDEN 0x8000U
#define VER_NDX_MASK 0x7FFFU
#define VER_FLG_BASE 0x1U
#define VER_FLG_WEAK 0x2U
#define VER_DEF_CURRENT 1U
#define VER_NEED_CURRENT 1U

#ifndef AT_NULL
#define AT_NULL 0U
#endif
#ifndef AT_PHDR
#define AT_PHDR 3U
#endif
#ifndef AT_PHENT
#define AT_PHENT 4U
#endif
#ifndef AT_PHNUM
#define AT_PHNUM 5U
#endif
#ifndef AT_PAGESZ
#define AT_PAGESZ 6U
#endif
#ifndef AT_BASE
#define AT_BASE 7U
#endif
#ifndef AT_FLAGS
#define AT_FLAGS 8U
#endif
#ifndef AT_ENTRY
#define AT_ENTRY 9U
#endif
#ifndef AT_UID
#define AT_UID 11U
#endif
#ifndef AT_EUID
#define AT_EUID 12U
#endif
#ifndef AT_GID
#define AT_GID 13U
#endif
#ifndef AT_EGID
#define AT_EGID 14U
#endif
#ifndef AT_HWCAP
#define AT_HWCAP 16U
#endif
#ifndef AT_SECURE
#define AT_SECURE 23U
#endif
#ifndef AT_RANDOM
#define AT_RANDOM 25U
#endif
#ifndef AT_EXECFN
#define AT_EXECFN 31U
#endif

#define LDSO_HWCAP_FP      (1ULL << 0)
#define LDSO_HWCAP_ASIMD   (1ULL << 1)
#define LDSO_HWCAP_AES     (1ULL << 3)
#define LDSO_HWCAP_PMULL   (1ULL << 4)
#define LDSO_HWCAP_SHA1    (1ULL << 5)
#define LDSO_HWCAP_SHA2    (1ULL << 6)
#define LDSO_HWCAP_CRC32   (1ULL << 7)
#define LDSO_HWCAP_ATOMICS (1ULL << 8)
#define LDSO_HWCAP_ASIMDDP (1ULL << 20)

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
#define R_AARCH64_IRELATIVE 1032U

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
    uint16_t vd_version;
    uint16_t vd_flags;
    uint16_t vd_ndx;
    uint16_t vd_cnt;
    uint32_t vd_hash;
    uint32_t vd_aux;
    uint32_t vd_next;
} LdsoElf64Verdef;

typedef struct {
    uint32_t vda_name;
    uint32_t vda_next;
} LdsoElf64Verdaux;

typedef struct {
    uint16_t vn_version;
    uint16_t vn_cnt;
    uint32_t vn_file;
    uint32_t vn_aux;
    uint32_t vn_next;
} LdsoElf64Verneed;

typedef struct {
    uint32_t vna_hash;
    uint16_t vna_flags;
    uint16_t vna_other;
    uint32_t vna_name;
    uint32_t vna_next;
} LdsoElf64Vernaux;

typedef struct {
    const char* name;
    uint32_t hash;
    uint16_t hidden;
} LdsoSymVersion;

#define LDSO_FAST_DTV_MAGIC 0x4C44545653494C54ULL

typedef struct {
    uint64_t generation;
    void* ptr;
    void* map_base;
    size_t map_size;
} LdsoDtvEntry;

typedef struct {
    uint64_t magic;
    uint64_t state_gen;
    uintptr_t tp;
    size_t cap;
    size_t map_size;
    LdsoDtvEntry entries[];
} LdsoFastDtv;

typedef struct {
    size_t modid;
    size_t offset;
} LdsoTlsDescArg;

#define LDSO_TLSDESC_CHUNK_CAP \
    ((LDSO_PAGE_SIZE - 2U * sizeof(uintptr_t)) / sizeof(LdsoTlsDescArg))

typedef struct LdsoTlsDescChunk {
    struct LdsoTlsDescChunk* next;
    size_t used;
    LdsoTlsDescArg items[LDSO_TLSDESC_CHUNK_CAP];
} LdsoTlsDescChunk;

_Static_assert(sizeof(LdsoTlsDescChunk) <= LDSO_PAGE_SIZE,
               "LdsoTlsDescChunk must fit in one page");

struct LdsoAtexitChunk;

typedef struct {
    size_t idx;
    uint64_t obj_gen;
} LdsoInitRecord;

typedef struct {
    uintptr_t tp;
    LdsoFastDtv* fast;
} LdsoThreadDtv;

typedef struct {
    uintptr_t start;
    size_t len;
    uint32_t prot;
} LdsoSegment;

typedef struct {
    uint32_t lock;
    uintptr_t owner;
    uint32_t depth;
} LdsoLock;

typedef struct {
    uintptr_t thread_token;
    int pending;
    char buf[LDSO_DLERROR_BUF_SIZE];
} LdsoThreadError;

// ABI-compatible with musl/glibc struct link_map (<link.h>).
typedef struct LdsoLinkMap {
    uintptr_t l_addr;
    char* l_name;
    const LdsoElf64Dyn* l_ld;
    struct LdsoLinkMap* l_next;
    struct LdsoLinkMap* l_prev;
} LdsoLinkMap;

_Static_assert(sizeof(LdsoLinkMap) == 5U * sizeof(uintptr_t),
               "LdsoLinkMap must match ABI struct link_map");

typedef struct {
    int used;
    int is_main;
    int is_ldso;
    int global;
    int relocated;
    int initialized;
    int fini_run;
    int relro_protected;
    int has_soname;
    int nodelete;
    uint32_t ref_count;
    char path[LDSO_PATH_MAX];
    char soname[LDSO_NAME_MAX];
    uintptr_t load_bias;
    uintptr_t map_base;
    uintptr_t map_end;
    uintptr_t entry;
    const LdsoElf64Phdr* phdr;
    uint16_t phnum;
    LdsoSegment segments[LDSO_MAX_SEGMENTS];
    size_t segment_count;
    const LdsoElf64Dyn* dyn;
    const char* strtab;
    size_t strsz;
    const LdsoElf64Sym* symtab;
    size_t sym_count;
    const LdsoElf64Rela* rela;
    size_t relasz;
    size_t relaent;
    const LdsoElf64Rela* jmprel;
    size_t pltrelsz;
    const uint32_t* gnu_hash;
    const uint32_t* sysv_hash;
    const uint16_t* versym;
    const LdsoElf64Verdef* verdef;
    size_t verdef_num;
    const LdsoElf64Verneed* verneed;
    size_t verneed_num;
    uintptr_t init_fn;
    uintptr_t fini_fn;
    const uintptr_t* init_array;
    size_t init_arraysz;
    const uintptr_t* fini_array;
    size_t fini_arraysz;
    uintptr_t relro_start;
    size_t relro_size;
    const char* rpath;
    const char* runpath;
    const char* needed[LDSO_MAX_NEEDED];
    size_t needed_count;
    uint16_t dep_indices[LDSO_MAX_NEEDED];
    size_t dep_count;
    int has_tls;
    int tls_is_dynamic;
    int tls_no_static_offset;
    uintptr_t tls_init_image;
    size_t tls_filesz;
    size_t tls_memsz;
    size_t tls_align;
    uint64_t tls_modid;
    uint64_t tls_generation;
    size_t tls_offset;
    LdsoTlsDescChunk* tlsdesc_chunks;
    uint64_t obj_gen;
    LdsoLinkMap link_map;
} LdsoObject;

typedef struct {
    uint32_t generation;
    uint32_t hash;
    uint32_t ver_hash;
    const char* name;
    const char* ver_name;
    uint64_t addr;
    const LdsoElf64Sym* sym;
    const LdsoObject* def_obj;
} LdsoSymCacheEntry;

typedef struct {
    LdsoObject objects[LDSO_MAX_OBJECTS];
    size_t object_count;
    uint32_t fs_root;
    uint32_t console;
    int secure;
    uintptr_t aux_random;
    uint64_t aux_hwcap;
    uint8_t aux_random_bytes[16];
    char execfn[LDSO_PATH_MAX];
    uintptr_t auxv[LDSO_AUXV_MAX_PAIRS * 2U];
    char ld_library_path[LDSO_ENV_MAX];
    char ld_preload[LDSO_ENV_MAX];
    char dlerror_buf[LDSO_DLERROR_BUF_SIZE];
    int dlerror_pending;
    LdsoLock lock;
    LdsoLock error_lock;
    uint32_t error_evict_cursor;
    LdsoThreadError thread_errors[LDSO_DLERROR_SLOTS];
    uintptr_t tls_block_base;
    size_t tls_block_size;
    uintptr_t tls_tp;
    size_t tls_bootstrap_used_above_tp;
    size_t tls_used_above_tp;
    size_t tls_cap_above_tp;
    uint64_t tls_next_modid;
    uint64_t tls_static_modid_max;
    uint64_t tls_generation;
    size_t tls_static_offsets[LDSO_MAX_OBJECTS + 1U];
    LdsoObject* tls_modid_to_obj[LDSO_MAX_OBJECTS + 1U];
    LdsoThreadDtv* tls_dtvs;
    size_t tls_dtv_count;
    size_t tls_dtv_cap;
    size_t tls_dtv_map_size;
    uint64_t dlpi_adds;
    uint64_t dlpi_subs;
    uint64_t obj_gen_seq;
    int fini_registered;
    LdsoInitRecord init_order[LDSO_MAX_OBJECTS];
    size_t init_order_count;
    uintptr_t real_cxa_atexit;
    uintptr_t real_atexit;
    struct LdsoAtexitChunk* atexit_chunks;
    size_t atexit_count;
    uint32_t resolve_generation;
    const LdsoObject* closure_requester;
    uint32_t closure_generation;
    uint8_t closure_mask[LDSO_MAX_OBJECTS];
    LdsoSymCacheEntry sym_cache[LDSO_SYM_CACHE_SETS][LDSO_SYM_CACHE_WAYS];
} LdsoState;

typedef int (*LdsoResolveFn)(LdsoState* state, const LdsoObject* requester,
                             const char* name, const LdsoSymVersion* ver,
                             int skip_copy_main,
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
int ldso_canonicalize_path(const char* path, char* out, size_t cap);
int ldso_obj_range_valid(const LdsoObject* obj, uintptr_t addr, size_t len,
                         uint32_t req_prot);
void ldso_parse_auxv(LdsoState* state, const uintptr_t* auxv);
uint64_t ldso_compute_hwcap(void);
void ldso_populate_auxv(LdsoState* state, uintptr_t uid, uintptr_t euid,
                        uintptr_t gid, uintptr_t egid, const char* execfn);
int ldso_resolve_exec_path(const char* argv0, const char* cwd,
                           const char* path_env, int secure,
                           int (*path_exists)(const char*, void*),
                           void* ctx, char* out, size_t cap);
int ldso_is_secure_scrubbed_env(const char* entry, size_t len);
int ldso_expand_rpath_entry(const char* entry, size_t entry_len,
                            const char* origin_path, int secure,
                            char* out, size_t cap);
void ldso_lock_acquire(LdsoLock* lock);
void ldso_lock_release(LdsoLock* lock);
void ld_set_error(LdsoState* state, const char* prefix, const char* detail);
char* ld_get_error(LdsoState* state);
void ld_console_write(uint32_t console, const char* msg);
__attribute__((noreturn)) void ld_die(uint32_t console, const char* msg);

uint32_t ldso_gnu_hash(const char* name);
uint32_t ldso_sysv_hash(const char* name);
int ldso_get_sym_version(const LdsoObject* obj, uint32_t sym_idx,
                         LdsoSymVersion* ver_out);
int ldso_lookup_in_object(const LdsoObject* obj, const char* name,
                          uint64_t* addr_out,
                          const LdsoElf64Sym** sym_out);
int ldso_lookup_in_object_versioned(const LdsoObject* obj, const char* name,
                                    const LdsoSymVersion* ver,
                                    uint64_t* addr_out,
                                    const LdsoElf64Sym** sym_out);
int ldso_lookup_in_object_hashed(const LdsoObject* obj, const char* name,
                                 uint32_t gnu_hash,
                                 int* sysv_ready, uint32_t* sysv_hash,
                                 uint64_t* addr_out,
                                 const LdsoElf64Sym** sym_out);
int ldso_lookup_in_object_hashed_ver(const LdsoObject* obj, const char* name,
                                     const LdsoSymVersion* ver,
                                     uint32_t gnu_hash,
                                     int* sysv_ready, uint32_t* sysv_hash,
                                     uint64_t* addr_out,
                                     const LdsoElf64Sym** sym_out);
void ldso_invalidate_resolve_cache(LdsoState* state);

int ldso_parse_dynamic(LdsoObject* obj, uintptr_t base,
                       const LdsoElf64Dyn* dyn);
int ldso_parse_phdrs(LdsoObject* obj, uintptr_t base,
                     const LdsoElf64Phdr* phdrs, uint16_t phnum);

LDSO_NO_STACK_PROTECTOR void ldso_self_relocate(uintptr_t base,
                                                const LdsoElf64Dyn* dyn);
int ldso_relocate_object(LdsoState* state, LdsoObject* obj,
                         LdsoResolveFn resolve);

int ldso_path_exists(LdsoState* state, const char* path);
int ldso_open_vmo(LdsoState* state, const char* path, uint32_t* vmo_out);
int ldso_map_vmo(LdsoState* state, uint32_t vmo, const char* path,
                 int is_main, LdsoObject* out);
void ldso_unmap_object(LdsoObject* obj);
int ldso_protect_relro(const LdsoObject* obj);

LdsoObject* ldso_find_loaded(LdsoState* state, const char* name);
int ldso_resolve_symbol(LdsoState* state, const LdsoObject* requester,
                        const char* name, int skip_copy_main,
                        uint64_t* addr_out, const LdsoElf64Sym** sym_out,
                        const LdsoObject** def_obj_out);
int ldso_resolve_symbol_versioned(LdsoState* state, const LdsoObject* requester,
                                  const char* name, const LdsoSymVersion* ver,
                                  int skip_copy_main,
                                  uint64_t* addr_out,
                                  const LdsoElf64Sym** sym_out,
                                  const LdsoObject** def_obj_out);
typedef int (*LdsoPreloadLoaderFn)(LdsoState* state, const char* name, void* ctx);
int ldso_foreach_preload_entry(LdsoState* state, const char* preload_list,
                               LdsoPreloadLoaderFn loader, void* ctx);
int ldso_load_preloads(LdsoState* state, const char* preload_list,
                       size_t* slots_out, size_t max_slots, size_t* count_out);
int ldso_load_object_deps(LdsoState* state, size_t root_slot, int global);
int ldso_load_library(LdsoState* state, const char* name,
                      const LdsoObject* requester, int global,
                      LdsoObject** out);
int ldso_relocate_and_protect_from(LdsoState* state, size_t first_index);
void ldso_promote_global(LdsoState* state, LdsoObject* root);

int ldso_tls_init(LdsoState* state);
int ldso_tls_assign_object(LdsoState* state, LdsoObject* obj);
void ldso_tls_invalidate_object(LdsoState* state, LdsoObject* obj);
LdsoTlsDescArg* ldso_tls_alloc_desc(LdsoObject* obj, uint64_t modid,
                                    size_t offset);
void ldso_tls_free_object_descs(LdsoObject* obj);
void* ldso_tls_get_addr_for_tp(LdsoState* state, uintptr_t tp, const size_t* v);
void* ldso_tls_peek_addr_locked(LdsoState* state, uintptr_t tp,
                                const LdsoObject* obj);
void ldso_tls_destroy_thread(LdsoState* state, uintptr_t tp);
void ldso_tls_destroy_all(LdsoState* state);
void ldso_arch_set_tp(uintptr_t tp);
uintptr_t ldso_arch_get_tp(void);
void __ldso_tlsdesc_static(void);
void __ldso_tlsdesc_dynamic(void);

void ldso_run_init_arrays(LdsoState* state, size_t first_index);
void ldso_run_fini_array(LdsoObject* obj);
void ldso_sync_link_maps(LdsoState* state);
void* ldso_dlsym_state(LdsoState* state, void* handle, const char* symbol,
                       const char* version, uintptr_t caller_pc);
int ldso_dlinfo_state(LdsoState* state, void* handle, int request, void* info);
int ldso_dlclose_state(LdsoState* state, void* handle);
void ldso_register_dlfcn_state(LdsoState* state);
LdsoState* ldso_get_dlfcn_state(void);
int ldso_cxa_atexit_wrapper(void (*func)(void*), void* arg, void* dso_handle);
int ldso_atexit_wrapper(void (*func)(void));
#ifdef LDSO_HOST_TEST
void ldso_atexit_destroy_all(LdsoState* state);
#endif
