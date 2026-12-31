#include <stddef.h>
#include <stdint.h>

typedef void (*SiltInitFn)(void);

__attribute__((weak)) extern SiltInitFn __init_array_start[];
__attribute__((weak)) extern SiltInitFn __init_array_end[];

int _dl_tls_info(uintptr_t* tp_out, size_t* headroom_out) {
    (void)tp_out;
    (void)headroom_out;
    return -1;
}

int _dl_tls_layout(size_t* above_tp_out, size_t* align_out, size_t* count_out) {
    (void)above_tp_out;
    (void)align_out;
    (void)count_out;
    return -1;
}

int _dl_tls_get_module(size_t index, void** image_out, size_t* filesz_out,
                       size_t* memsz_out, size_t* align_out,
                       size_t* offset_out) {
    (void)index;
    (void)image_out;
    (void)filesz_out;
    (void)memsz_out;
    (void)align_out;
    (void)offset_out;
    return -1;
}

void _dl_tls_destroy_thread(uintptr_t tp) {
    (void)tp;
}

void _dl_run_init_arrays(void) {
    for (SiltInitFn* fn = __init_array_start; fn < __init_array_end; fn++) {
        if (*fn) (*fn)();
    }
}

static volatile uint32_t g_atomic8_lock = 0;

static inline void atomic8_lock(void) {
    while (__atomic_exchange_n(&g_atomic8_lock, 1U, __ATOMIC_ACQUIRE) != 0U) {
    }
}

static inline void atomic8_unlock(void) {
    __atomic_store_n(&g_atomic8_lock, 0U, __ATOMIC_RELEASE);
}

uint64_t __atomic_load_8(const volatile void* ptr, int memorder) {
    (void)memorder;
    atomic8_lock();
    uint64_t v = *(const volatile uint64_t*)ptr;
    atomic8_unlock();
    return v;
}

void __atomic_store_8(volatile void* ptr, uint64_t val, int memorder) {
    (void)memorder;
    atomic8_lock();
    *(volatile uint64_t*)ptr = val;
    atomic8_unlock();
}

uint64_t __atomic_exchange_8(volatile void* ptr, uint64_t val, int memorder) {
    (void)memorder;
    atomic8_lock();
    uint64_t old = *(volatile uint64_t*)ptr;
    *(volatile uint64_t*)ptr = val;
    atomic8_unlock();
    return old;
}

_Bool __atomic_compare_exchange_8(volatile void* ptr, void* expected,
                                  uint64_t desired, _Bool weak,
                                  int success_mo, int failure_mo) {
    (void)weak;
    (void)success_mo;
    (void)failure_mo;
    atomic8_lock();
    uint64_t cur = *(volatile uint64_t*)ptr;
    uint64_t exp = *(uint64_t*)expected;
    _Bool ok = (cur == exp);
    if (ok) {
        *(volatile uint64_t*)ptr = desired;
    } else {
        *(uint64_t*)expected = cur;
    }
    atomic8_unlock();
    return ok;
}

uint64_t __atomic_fetch_add_8(volatile void* ptr, uint64_t val, int memorder) {
    (void)memorder;
    atomic8_lock();
    uint64_t old = *(volatile uint64_t*)ptr;
    *(volatile uint64_t*)ptr = old + val;
    atomic8_unlock();
    return old;
}
