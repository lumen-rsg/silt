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

const uintptr_t* _dl_get_auxv(void) {
    return NULL;
}

void _dl_run_init_arrays(void) {
    for (SiltInitFn* fn = __init_array_start; fn < __init_array_end; fn++) {
        if (*fn) (*fn)();
    }
}
