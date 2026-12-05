#include "ldso_internal.h"

#include "libneva.h"

static size_t tls_align_up(size_t value, size_t align) {
    if (align <= 1U) return value;
    size_t mask = align - 1U;
    return (value + mask) & ~mask;
}

static size_t tls_page_up(size_t value) {
    return (value + LDSO_PAGE_SIZE - 1U) & ~(size_t)(LDSO_PAGE_SIZE - 1U);
}

static void copy_tls_image(uintptr_t tp, const LdsoObject* obj) {
    if (!tp || !obj || !obj->has_tls) return;
    uint8_t* dst = (uint8_t*)(tp + obj->tls_offset);
    if (obj->tls_filesz > 0 && obj->tls_init_image) {
        ld_memcpy(dst, (const void*)obj->tls_init_image, obj->tls_filesz);
    }
    if (obj->tls_memsz > obj->tls_filesz) {
        ld_memset(dst + obj->tls_filesz, 0, obj->tls_memsz - obj->tls_filesz);
    }
}

int ldso_tls_init(LdsoState* state) {
    if (!state) return -1;
    size_t cursor = LDSO_TLS_GAP_ABOVE_TP;
    state->tls_next_modid = 0;

    for (size_t i = 0; i < state->object_count; i++) {
        LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->has_tls) continue;
        size_t align = obj->tls_align < 16U ? 16U : obj->tls_align;
        cursor = tls_align_up(cursor, align);
        obj->tls_offset = cursor;
        obj->tls_modid = ++state->tls_next_modid;
        cursor += obj->tls_memsz;
    }

    size_t block_size = tls_page_up(
        LDSO_TLS_HEADROOM + cursor + LDSO_TLS_SURPLUS);
    int64_t mapped = sys_mmap_raw(
        NULL, block_size, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
        NEVA_INVALID_HANDLE, 0);
    if (mapped < (int64_t)USER_MMAP_BASE) {
        ld_set_error(state, "failed to allocate TLS block", "");
        return -1;
    }

    state->tls_block_base = (uintptr_t)mapped;
    state->tls_block_size = block_size;
    state->tls_tp = state->tls_block_base + LDSO_TLS_HEADROOM;
    state->tls_used_above_tp = cursor;
    state->tls_cap_above_tp = block_size - LDSO_TLS_HEADROOM;

    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (obj->used && obj->has_tls) {
            copy_tls_image(state->tls_tp, obj);
        }
    }

    ldso_arch_set_tp(state->tls_tp);
    return 0;
}

int ldso_tls_assign_object(LdsoState* state, LdsoObject* obj) {
    if (!state) return -1;
    if (!obj || !obj->has_tls || obj->tls_modid != 0) return 0;
    if (!state->tls_tp) {
        ld_set_error(state, "TLS not initialized for ", obj->soname);
        return -1;
    }

    size_t align = obj->tls_align < 16U ? 16U : obj->tls_align;
    size_t offset = tls_align_up(state->tls_used_above_tp, align);
    if (offset > state->tls_cap_above_tp
        || obj->tls_memsz > state->tls_cap_above_tp - offset) {
        ld_set_error(state, "static TLS surplus exhausted: ", obj->soname);
        return -1;
    }

    obj->tls_offset = offset;
    obj->tls_modid = ++state->tls_next_modid;
    state->tls_used_above_tp = offset + obj->tls_memsz;
    copy_tls_image(state->tls_tp, obj);
    return 0;
}

__attribute__((visibility("default")))
void* __tls_get_addr(const size_t* v) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !v || !state->tls_tp) return NULL;
    uintptr_t tp = ldso_arch_get_tp();
    if (!tp) tp = state->tls_tp;
    uint64_t modid = (uint64_t)v[0];
    size_t offset = v[1];
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (obj->used && obj->has_tls && obj->tls_modid == modid) {
            return (void*)(tp + obj->tls_offset + offset);
        }
    }
    return NULL;
}

__attribute__((visibility("default")))
int _dl_tls_info(uintptr_t* tp_out, size_t* headroom_out) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !state->tls_tp) return -1;
    if (tp_out) *tp_out = state->tls_tp;
    if (headroom_out) *headroom_out = LDSO_TLS_HEADROOM;
    return 0;
}

__attribute__((visibility("default")))
int _dl_tls_layout(size_t* above_tp_out, size_t* align_out, size_t* count_out) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !state->tls_tp) return -1;
    size_t max_align = 16U;
    size_t count = 0U;
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (obj->used && obj->has_tls) {
            if (obj->tls_align > max_align) max_align = obj->tls_align;
            count++;
        }
    }
    if (above_tp_out) *above_tp_out = state->tls_used_above_tp;
    if (align_out) *align_out = max_align;
    if (count_out) *count_out = count;
    return 0;
}

__attribute__((visibility("default")))
int _dl_tls_get_module(size_t index, void** image_out, size_t* filesz_out,
                       size_t* memsz_out, size_t* align_out,
                       size_t* offset_out) {
    LdsoState* state = ldso_get_dlfcn_state();
    if (!state || !state->tls_tp) return -1;
    size_t seen = 0U;
    for (size_t i = 0; i < state->object_count; i++) {
        const LdsoObject* obj = &state->objects[i];
        if (!obj->used || !obj->has_tls) continue;
        if (seen == index) {
            if (image_out) *image_out = (void*)(uintptr_t)obj->tls_init_image;
            if (filesz_out) *filesz_out = obj->tls_filesz;
            if (memsz_out) *memsz_out = obj->tls_memsz;
            if (align_out) *align_out = obj->tls_align < 16U ? 16U : obj->tls_align;
            if (offset_out) *offset_out = obj->tls_offset;
            return 0;
        }
        seen++;
    }
    return -1;
}
