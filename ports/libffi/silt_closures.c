#include <ffi.h>
#include <ffi_common.h>
#include <tramp.h>
#include <stdint.h>
#include <stdlib.h>

#define SILT_FFI_TRAMP_SLOTS 2048u
#define SILT_FFI_TRAMP_ENTRY_BYTES 16u
#define SILT_FFI_TRAMP_WORDS (SILT_FFI_TRAMP_SLOTS / 64u)

typedef struct {
    void *data;   /* offset 0 -> loaded into x17 */
    void *target; /* offset 8 -> loaded into x16 */
} SiltFfiTrampParm;

_Static_assert(sizeof(SiltFfiTrampParm) == 16u, "SiltFfiTrampParm must be 16 bytes");

FFI_HIDDEN SiltFfiTrampParm silt_ffi_tramp_params[SILT_FFI_TRAMP_SLOTS];
extern char silt_ffi_tramp_table[] FFI_HIDDEN;

static uint64_t g_tramp_used[SILT_FFI_TRAMP_WORDS];
static volatile int g_tramp_lock = 0;

static void tramp_lock(void) {
    while (__atomic_test_and_set(&g_tramp_lock, __ATOMIC_ACQUIRE)) {
    }
}

static void tramp_unlock(void) {
    __atomic_clear(&g_tramp_lock, __ATOMIC_RELEASE);
}

static int tramp_ptr_to_index(const void *ptr, size_t *out_idx) {
    uintptr_t base = (uintptr_t)&silt_ffi_tramp_params[0];
    uintptr_t end = (uintptr_t)&silt_ffi_tramp_params[SILT_FFI_TRAMP_SLOTS];
    uintptr_t p = (uintptr_t)ptr;

    if (p < base || p >= end || ((p - base) % sizeof(SiltFfiTrampParm)) != 0) {
        return 0;
    }
    *out_idx = (size_t)((p - base) / sizeof(SiltFfiTrampParm));
    return 1;
}

int ffi_tramp_is_supported(void) {
    return 1;
}

void *ffi_tramp_alloc(int flags) {
    (void)flags;
    void *res = NULL;

    tramp_lock();
    for (size_t w = 0; w < SILT_FFI_TRAMP_WORDS; w++) {
        uint64_t word = g_tramp_used[w];
        if (word != UINT64_MAX) {
            unsigned bit = (unsigned)__builtin_ctzll(~word);
            size_t idx = (w * 64u) + bit;
            g_tramp_used[w] = word | (1ULL << bit);
            silt_ffi_tramp_params[idx].data = NULL;
            silt_ffi_tramp_params[idx].target = NULL;
            res = &silt_ffi_tramp_params[idx];
            break;
        }
    }
    tramp_unlock();
    return res;
}

void ffi_tramp_set_parms(void *arg, void *target, void *data) {
    size_t idx = 0;
    if (!tramp_ptr_to_index(arg, &idx)) {
        return;
    }
    __atomic_store_n(&silt_ffi_tramp_params[idx].data, data, __ATOMIC_RELEASE);
    __atomic_store_n(&silt_ffi_tramp_params[idx].target, target, __ATOMIC_RELEASE);
}

void *ffi_tramp_get_addr(void *arg) {
    size_t idx = 0;
    if (!tramp_ptr_to_index(arg, &idx)) {
        return NULL;
    }
    return (void *)(silt_ffi_tramp_table + (idx * SILT_FFI_TRAMP_ENTRY_BYTES));
}

void ffi_tramp_free(void *arg) {
    size_t idx = 0;
    if (!tramp_ptr_to_index(arg, &idx)) {
        return;
    }
    tramp_lock();
    __atomic_store_n(&silt_ffi_tramp_params[idx].target, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&silt_ffi_tramp_params[idx].data, NULL, __ATOMIC_RELEASE);
    g_tramp_used[idx / 64u] &= ~(1ULL << (idx % 64u));
    tramp_unlock();
}

FFI_HIDDEN int ffi_tramp_is_present(void *closure_ptr) {
    size_t idx = 0;
    if (!closure_ptr) {
        return 0;
    }
    void *ftramp = ((ffi_closure *)closure_ptr)->ftramp;
    if (!tramp_ptr_to_index(ftramp, &idx)) {
        return 0;
    }
    return (int)((__atomic_load_n(&g_tramp_used[idx / 64u], __ATOMIC_ACQUIRE) >> (idx % 64u)) & 1u);
}

void *ffi_closure_alloc(size_t size, void **code) {
    if (!code) {
        return NULL;
    }
    if (size < sizeof(ffi_closure)) {
        size = sizeof(ffi_closure);
    }
    void *ptr = calloc(1, size);
    if (!ptr) {
        return NULL;
    }
    void *ftramp = ffi_tramp_alloc(0);
    if (!ftramp) {
        free(ptr);
        return NULL;
    }
    ((ffi_closure *)ptr)->ftramp = ftramp;
    *code = FFI_FN(ffi_tramp_get_addr(ftramp));
    return ptr;
}

void ffi_closure_free(void *ptr) {
    if (!ptr) {
        return;
    }
    if (ffi_tramp_is_present(ptr)) {
        ffi_tramp_free(((ffi_closure *)ptr)->ftramp);
        ((ffi_closure *)ptr)->ftramp = NULL;
    }
    free(ptr);
}

FFI_HIDDEN void *ffi_data_to_code_pointer(void *data) {
    if (ffi_tramp_is_present(data)) {
        return ffi_tramp_get_addr(((ffi_closure *)data)->ftramp);
    }
    return data;
}

/* Neva enables SCTLR_EL1.{UCT,UCI} on all CPUs, permitting EL0 reads of
 * CTR_EL0 and DC CVAU / IC IVAU cache maintenance. Do NOT override
 * __aarch64_sync_cache_range here so libffi's __builtin___clear_cache calls
 * link directly against libgcc.a's real AArch64 cache-maintenance routine
 * (mrs ctr_el0 + dc cvau + dsb ish + ic ivau + dsb ish + isb). */
