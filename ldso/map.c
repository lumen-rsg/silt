#include "ldso_internal.h"

#include "filesystem_service.h"
#include "libneva.h"

// Kernel atomic replacement flag (ports/neva_abi.h: VM_MAP_FIXED = 1U << 6).
#define LDSO_VM_MAP_FIXED (1U << 6)

static uintptr_t page_down(uintptr_t v) {
    return v & ~(uintptr_t)(LDSO_PAGE_SIZE - 1U);
}

static uint64_t page_down_u64(uint64_t v) {
    return v & ~(uint64_t)(LDSO_PAGE_SIZE - 1U);
}

static int page_up_u64(uint64_t v, uint64_t* out) {
    uint64_t sum = 0;
    if (__builtin_add_overflow(v, (uint64_t)(LDSO_PAGE_SIZE - 1U), &sum)) {
        return -1;
    }
    *out = sum & ~(uint64_t)(LDSO_PAGE_SIZE - 1U);
    return 0;
}

static int page_up_size(size_t v, size_t* out) {
    size_t sum = 0;
    if (__builtin_add_overflow(v, (size_t)(LDSO_PAGE_SIZE - 1U), &sum)) {
        return -1;
    }
    *out = sum & ~(size_t)(LDSO_PAGE_SIZE - 1U);
    return 0;
}

static NevaServiceResult ldso_service_call(
        uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
        uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    // Yield briefly for transient port-queue bursts during SMP boot; never
    // sleep in ms loops on permanent quota errors.
    for (uint32_t attempt = 0; attempt < 8U; attempt++) {
        NevaServiceResult res = sys_service_call(
            remote, method, arg0, arg1, transfer_handle,
            payload_length, deadline);
        if (res.status != NEVA_STATUS_WOULD_BLOCK
            && res.status != NEVA_STATUS_LIMIT_REACHED) {
            return res;
        }
        sys_yield();
    }
    return sys_service_call(
        remote, method, arg0, arg1, transfer_handle,
        payload_length, deadline);
}

int ldso_path_exists(LdsoState* state, const char* path) {
    if (!state || !state->fs_root || !path || !path[0]) return 0;
    size_t length = ld_strlen(path);
    if (length == 0U || length > NEVA_FS_PATH_MAX) return 0;
    uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    ld_memset(payload, 0, sizeof(NevaFsResolveV1));
    NevaFsResolveV1* req = (NevaFsResolveV1*)payload;
    *req = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .path_offset = sizeof(*req),
        .path_length = (uint16_t)length,
        .resolve_flags = 0,
        .requested_rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ,
        .expected_namespace_generation = 1,
    };
    ld_memcpy(payload + sizeof(*req), path, length);

    NevaServiceResult file = ldso_service_call(
        state->fs_root, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*req) + (uint32_t)length, NEVA_DEADLINE_INFINITE);
    if (file.status != NEVA_STATUS_OK || !file.handle) return 0;
    (void)sys_handle_close(file.handle);
    return 1;
}

int ldso_open_vmo(LdsoState* state, const char* path, uint32_t* vmo_out) {
    if (!state || !state->fs_root || !path || !vmo_out) return -1;
    *vmo_out = NEVA_INVALID_HANDLE;

    size_t length = ld_strlen(path);
    if (length == 0 || length > NEVA_FS_PATH_MAX) return -1;
    uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    ld_memset(payload, 0, sizeof(NevaFsResolveV1));
    NevaFsResolveV1* req = (NevaFsResolveV1*)payload;
    *req = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .path_offset = sizeof(*req),
        .path_length = (uint16_t)length,
        .resolve_flags = 0,
        .requested_rights = HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ,
        .expected_namespace_generation = 1,
    };
    ld_memcpy(payload + sizeof(*req), path, length);

    NevaServiceResult file = ldso_service_call(
        state->fs_root, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        sizeof(*req) + (uint32_t)length, NEVA_DEADLINE_INFINITE);
    if (file.status != NEVA_STATUS_OK || !file.handle) return -1;

    NevaServiceResult pager = ldso_service_call(
        file.handle, REMOTE_FILE_RPC_OPEN_PAGER,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(file.handle);
    if (pager.status != NEVA_STATUS_OK || !pager.handle) return -1;

    NevaServiceResult vmo = ldso_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(pager.handle);
    if (vmo.status != NEVA_STATUS_OK || !vmo.handle) return -1;

    *vmo_out = vmo.handle;
    return 0;
}

void ldso_unmap_object(LdsoObject* obj) {
    if (!obj) return;
    if (obj->segment_count > 0U) {
        for (size_t i = 0; i < obj->segment_count; i++) {
            if (obj->segments[i].start && obj->segments[i].len) {
                (void)sys_munmap((void*)obj->segments[i].start,
                                 obj->segments[i].len);
            }
        }
    } else if (obj->map_base && obj->map_end > obj->map_base) {
        (void)sys_munmap((void*)obj->map_base, obj->map_end - obj->map_base);
    }
    obj->segment_count = 0;
    obj->map_base = 0;
    obj->map_end = 0;
}

int ldso_protect_relro(const LdsoObject* obj) {
    if (!obj || obj->relro_size == 0) return 0;
    uintptr_t relro_end = 0;
    if (__builtin_add_overflow(obj->relro_start, obj->relro_size, &relro_end)) {
        return -1;
    }
    if (!ldso_obj_range_valid(obj, obj->relro_start, obj->relro_size,
                              LDSO_SEG_PROT_R)) {
        return -1;
    }
    uintptr_t start = page_down(obj->relro_start);
    uintptr_t end = page_down(relro_end);
    if (end <= start) return 0;
    if (!ldso_obj_range_valid(obj, start, end - start, LDSO_SEG_PROT_R)) {
        return -1;
    }
    return sys_mprotect((void*)start, end - start, VM_PROT_READ)
        == NEVA_STATUS_OK ? 0 : -1;
}

static int validate_and_span(const LdsoElf64Ehdr* hdr,
                             const LdsoElf64Phdr* phdrs,
                             uint64_t vmo_size,
                             int is_main,
                             uintptr_t* min_va_out,
                             uintptr_t* max_va_out) {
    uintptr_t min_va = UINTPTR_MAX;
    uintptr_t max_va = 0;
    uintptr_t load_starts[64];
    uintptr_t load_ends[64];
    int load_count = 0;
    int entry_in_exec = 0;
    int need_entry_exec = is_main || (hdr->e_entry != 0U);

    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        const LdsoElf64Phdr* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;

        uint64_t file_end = 0;
        uint64_t va_end = 0;
        uint64_t p_end_u64 = 0;
        if (ph->p_filesz > ph->p_memsz
            || __builtin_add_overflow(ph->p_offset, ph->p_filesz, &file_end)
            || file_end > vmo_size
            || __builtin_add_overflow(ph->p_vaddr, ph->p_memsz, &va_end)
            || page_up_u64(va_end, &p_end_u64) < 0
            || p_end_u64 > (uint64_t)UINTPTR_MAX
            || (ph->p_flags & PF_R) == 0
            || (ph->p_flags & (PF_W | PF_X)) == (PF_W | PF_X)
            || ((ph->p_offset ^ ph->p_vaddr) & (LDSO_PAGE_SIZE - 1U)) != 0) {
            return -1;
        }
        uintptr_t p_start = (uintptr_t)page_down_u64(ph->p_vaddr);
        uintptr_t p_end = (uintptr_t)p_end_u64;
        if (p_end <= p_start) return -1;

        // Reject overlapping PT_LOAD page ranges before atomic VM_MAP_FIXED.
        for (int k = 0; k < load_count; k++) {
            if (p_start < load_ends[k] && p_end > load_starts[k]) {
                return -1;
            }
        }
        if (load_count >= 64) return -1;
        load_starts[load_count] = p_start;
        load_ends[load_count] = p_end;

        if (need_entry_exec && (ph->p_flags & PF_X) != 0
            && hdr->e_entry >= ph->p_vaddr && hdr->e_entry < va_end) {
            entry_in_exec = 1;
        }
        if (p_start < min_va) min_va = p_start;
        if (p_end > max_va) max_va = p_end;
        load_count++;
    }
    if (load_count == 0 || min_va >= max_va) return -1;
    if (need_entry_exec && !entry_in_exec) return -1;
    *min_va_out = min_va;
    *max_va_out = max_va;
    return 0;
}

static int copy_segment_data(uint32_t vmo, uintptr_t dst_vaddr,
                             uint64_t p_offset, uint64_t p_filesz) {
    if (p_filesz == 0) return 0;
    if (p_filesz > (uint64_t)SIZE_MAX) return -1;

    uint64_t file_page_start = page_down_u64(p_offset);
    size_t file_page_off = (size_t)(p_offset - file_page_start);
    size_t copy_bytes = 0;
    size_t copy_map_len = 0;
    if (__builtin_add_overflow(file_page_off, (size_t)p_filesz, &copy_bytes)
        || page_up_size(copy_bytes, &copy_map_len) < 0
        || copy_map_len == 0) {
        return -1;
    }
    int64_t ro_src = sys_mmap_raw(
        NULL, copy_map_len, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, vmo, file_page_start);
    if (ro_src < (int64_t)USER_MMAP_BASE) return -1;
    ld_memcpy((void*)dst_vaddr,
              (const uint8_t*)(uintptr_t)ro_src + file_page_off,
              (size_t)p_filesz);
    (void)sys_munmap((void*)(uintptr_t)ro_src, copy_map_len);
    return 0;
}

static int64_t reserve_anon_window(size_t span) {
    if (span == 0U) return NEVA_STATUS_INVALID_ARGUMENT;
    // Keep the PROT_NONE reservation live across all PT_LOAD mappings and
    // atomically overwrite each segment with VM_MAP_FIXED to eliminate the
    // multithreaded dlopen() VA race.
    return sys_mmap_raw(
        NULL, span, VM_PROT_NONE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
        NEVA_INVALID_HANDLE, 0);
}

static void release_window_gaps(uintptr_t map_base, uintptr_t map_end,
                                const LdsoObject* obj) {
    if (!obj || map_end <= map_base || obj->segment_count == 0U) return;
    uintptr_t starts[LDSO_MAX_SEGMENTS];
    uintptr_t ends[LDSO_MAX_SEGMENTS];
    size_t n = obj->segment_count < LDSO_MAX_SEGMENTS
        ? obj->segment_count : LDSO_MAX_SEGMENTS;
    for (size_t i = 0; i < n; i++) {
        starts[i] = obj->segments[i].start;
        ends[i] = obj->segments[i].start + obj->segments[i].len;
    }
    for (size_t i = 1; i < n; i++) {
        uintptr_t ks = starts[i];
        uintptr_t ke = ends[i];
        size_t j = i;
        while (j > 0 && starts[j - 1U] > ks) {
            starts[j] = starts[j - 1U];
            ends[j] = ends[j - 1U];
            j--;
        }
        starts[j] = ks;
        ends[j] = ke;
    }
    uintptr_t cursor = map_base;
    for (size_t i = 0; i < n; i++) {
        if (starts[i] > cursor) {
            (void)sys_munmap((void*)cursor, starts[i] - cursor);
        }
        if (ends[i] > cursor) cursor = ends[i];
    }
    if (map_end > cursor) {
        (void)sys_munmap((void*)cursor, map_end - cursor);
    }
}

static int seg_page_bounds(uintptr_t load_bias, const LdsoElf64Phdr* ph,
                           uintptr_t* start_out, uintptr_t* end_out) {
    uint64_t va_end = 0;
    uint64_t va_page_end = 0;
    uintptr_t seg_start = 0;
    uintptr_t seg_end = 0;
    if (__builtin_add_overflow(ph->p_vaddr, ph->p_memsz, &va_end)
        || page_up_u64(va_end, &va_page_end) < 0
        || __builtin_add_overflow(load_bias,
                                  (uintptr_t)page_down_u64(ph->p_vaddr),
                                  &seg_start)
        || __builtin_add_overflow(load_bias, (uintptr_t)va_page_end, &seg_end)
        || seg_end <= seg_start) {
        return -1;
    }
    *start_out = seg_start;
    *end_out = seg_end;
    return 0;
}

int ldso_map_vmo(LdsoState* state, uint32_t vmo, const char* path,
                 int is_main, LdsoObject* out) {
    if (!state || !vmo || !path || !out) return -1;
    ld_memset(out, 0, sizeof(*out));

    NevaVmObjectInfoV1 info = { 0 };
    if ((NevaStatus)(int64_t)sys_rpc(
            vmo, VM_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK
        || info.magic != NEVA_VM_OBJECT_INFO_MAGIC
        || info.size_bytes < LDSO_PAGE_SIZE) {
        return -1;
    }

    uint64_t vmo_page_size = 0;
    if (page_up_u64(info.size_bytes, &vmo_page_size) < 0
        || vmo_page_size < LDSO_PAGE_SIZE) {
        return -1;
    }
    // Map only page 0 to inspect ELF headers/PHDRs and immediately unmap it.
    // Writable PT_LOAD segments use NV-H11 private COW VMO mappings directly
    // (avoiding eager full-VMO mapping and .data memcpy).
    int64_t top = sys_mmap_raw(
        NULL, LDSO_PAGE_SIZE, VM_PROT_READ,
        VM_MAP_PRIVATE | VM_MAP_DONTFORK, vmo, 0);
    if (top < (int64_t)USER_MMAP_BASE) return -1;

    LdsoElf64Ehdr hdr;
    LdsoElf64Phdr phdrs[64];
    ld_memcpy(&hdr, (const void*)(uintptr_t)top, sizeof(hdr));
    int hdr_ok = hdr.e_ident[0] == ELFMAG0 && hdr.e_ident[1] == ELFMAG1
        && hdr.e_ident[2] == ELFMAG2 && hdr.e_ident[3] == ELFMAG3
        && hdr.e_ident[4] == ELFCLASS64 && hdr.e_ident[5] == ELFDATA2LSB
        && hdr.e_ident[6] == EV_CURRENT
        && hdr.e_type == ET_DYN && hdr.e_machine == EM_AARCH64
        && hdr.e_phentsize == sizeof(LdsoElf64Phdr)
        && hdr.e_phnum > 0 && hdr.e_phnum <= 64U
        && hdr.e_phoff <= LDSO_PAGE_SIZE
        && (uint64_t)hdr.e_phnum * sizeof(LdsoElf64Phdr)
               <= LDSO_PAGE_SIZE - hdr.e_phoff;
    if (hdr_ok) {
        ld_memcpy(phdrs,
                  (const uint8_t*)(uintptr_t)top + hdr.e_phoff,
                  (size_t)hdr.e_phnum * sizeof(LdsoElf64Phdr));
    }
    (void)sys_munmap((void*)(uintptr_t)top, LDSO_PAGE_SIZE);

    uintptr_t min_va = 0;
    uintptr_t max_va = 0;
    if (!hdr_ok
        || validate_and_span(&hdr, phdrs, info.size_bytes, is_main,
                             &min_va, &max_va) < 0) {
        return -1;
    }
    size_t span = max_va - min_va;
    int64_t window = reserve_anon_window(span);
    if (window < (int64_t)USER_MMAP_BASE) {
        return -1;
    }

    uintptr_t map_base = (uintptr_t)window;
    uintptr_t map_end = 0;
    if (map_base < min_va || __builtin_add_overflow(map_base, span, &map_end)) {
        (void)sys_munmap((void*)map_base, span);
        return -1;
    }
    uintptr_t load_bias = map_base - min_va;
    out->load_bias = load_bias;
    out->map_base = map_base;
    out->map_end = map_end;
    if (hdr.e_entry != 0U) {
        if (__builtin_add_overflow(load_bias, (uintptr_t)hdr.e_entry,
                                   &out->entry)) {
            goto fail;
        }
    } else {
        out->entry = 0;
    }

    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        const LdsoElf64Phdr* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        if (out->segment_count >= LDSO_MAX_SEGMENTS) goto fail;

        uintptr_t seg_page_start = 0;
        uintptr_t seg_page_end = 0;
        if (seg_page_bounds(load_bias, ph, &seg_page_start, &seg_page_end) < 0) {
            goto fail;
        }
        uint64_t file_page_off = page_down_u64(ph->p_offset);

        if ((ph->p_flags & PF_W) != 0) {
            size_t seg_page_len = seg_page_end - seg_page_start;
            if (ph->p_filesz == 0U) {
                int64_t mapped = sys_mmap_raw(
                    (void*)seg_page_start, seg_page_len,
                    VM_PROT_READ | VM_PROT_WRITE,
                    VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | LDSO_VM_MAP_FIXED
                        | VM_MAP_INHERIT,
                    NEVA_INVALID_HANDLE, 0);
                if (mapped != (int64_t)seg_page_start) goto fail;
                out->segments[out->segment_count++] = (LdsoSegment){
                    .start = seg_page_start,
                    .len = seg_page_len,
                    .prot = LDSO_SEG_PROT_R | LDSO_SEG_PROT_W,
                };
            } else {
                // NV-H11 / SILT-H01: Map file-backed .data pages directly as
                // private COW on the read-only pager VMO so untouched pages
                // stay shared with the page cache (zero eager memcpy).
                uint64_t file_end_va = ph->p_vaddr + ph->p_filesz;
                uint64_t file_page_end_u64 = 0;
                uintptr_t file_page_end = 0;
                if (page_up_u64(file_end_va, &file_page_end_u64) < 0
                    || __builtin_add_overflow(load_bias,
                                              (uintptr_t)file_page_end_u64,
                                              &file_page_end)
                    || file_page_end <= seg_page_start
                    || file_page_end > seg_page_end) {
                    goto fail;
                }
                size_t file_map_len = file_page_end - seg_page_start;
                size_t bss_len = seg_page_end - file_page_end;
                size_t segs_needed = bss_len > 0U ? 2U : 1U;
                int cow_mapped = 0;
                if (file_page_off <= info.size_bytes
                    && (uint64_t)file_map_len <= info.size_bytes - file_page_off
                    && out->segment_count + segs_needed <= LDSO_MAX_SEGMENTS) {
                    int64_t mapped = sys_mmap_raw(
                        (void*)seg_page_start, file_map_len,
                        VM_PROT_READ | VM_PROT_WRITE,
                        VM_MAP_PRIVATE | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                        vmo, file_page_off);
                    if (mapped == (int64_t)seg_page_start) {
                        out->segments[out->segment_count++] = (LdsoSegment){
                            .start = seg_page_start,
                            .len = file_map_len,
                            .prot = LDSO_SEG_PROT_R | LDSO_SEG_PROT_W,
                        };
                        if (ph->p_memsz > ph->p_filesz) {
                            uintptr_t tail_start = 0;
                            if (__builtin_add_overflow(load_bias,
                                                       (uintptr_t)file_end_va,
                                                       &tail_start)
                                || tail_start > file_page_end) {
                                goto fail;
                            }
                            if (tail_start < file_page_end) {
                                ld_memset((void*)tail_start, 0,
                                          file_page_end - tail_start);
                            }
                        }
                        if (bss_len > 0U) {
                            int64_t bss_map = sys_mmap_raw(
                                (void*)file_page_end, bss_len,
                                VM_PROT_READ | VM_PROT_WRITE,
                                VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
                                    | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                                NEVA_INVALID_HANDLE, 0);
                            if (bss_map != (int64_t)file_page_end) goto fail;
                            out->segments[out->segment_count++] = (LdsoSegment){
                                .start = file_page_end,
                                .len = bss_len,
                                .prot = LDSO_SEG_PROT_R | LDSO_SEG_PROT_W,
                            };
                        }
                        cow_mapped = 1;
                    } else if (mapped != NEVA_STATUS_ACCESS_DENIED
                               && mapped != NEVA_STATUS_INVALID_ARGUMENT) {
                        goto fail;
                    }
                }
                if (!cow_mapped) {
                    int64_t mapped = sys_mmap_raw(
                        (void*)seg_page_start, seg_page_len,
                        VM_PROT_READ | VM_PROT_WRITE,
                        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
                            | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                        NEVA_INVALID_HANDLE, 0);
                    if (mapped != (int64_t)seg_page_start) goto fail;
                    out->segments[out->segment_count++] = (LdsoSegment){
                        .start = seg_page_start,
                        .len = seg_page_len,
                        .prot = LDSO_SEG_PROT_R | LDSO_SEG_PROT_W,
                    };
                    uintptr_t dst_va = 0;
                    if (__builtin_add_overflow(load_bias,
                                               (uintptr_t)ph->p_vaddr, &dst_va)
                        || copy_segment_data(vmo, dst_va, ph->p_offset,
                                             ph->p_filesz) < 0) {
                        goto fail;
                    }
                }
            }
        } else {
            VmProt prot = (ph->p_flags & PF_X) != 0
                ? (VM_PROT_READ | VM_PROT_EXEC) : VM_PROT_READ;
            uint32_t seg_prot = (ph->p_flags & PF_X) != 0
                ? (LDSO_SEG_PROT_R | LDSO_SEG_PROT_X) : LDSO_SEG_PROT_R;

            if (ph->p_filesz == ph->p_memsz) {
                for (uint16_t j = (uint16_t)(i + 1U); j < hdr.e_phnum; j++) {
                    const LdsoElf64Phdr* next = &phdrs[j];
                    if (next->p_type != PT_LOAD || next->p_memsz == 0) continue;
                    if ((next->p_flags & PF_W) != 0
                        || next->p_filesz != next->p_memsz) {
                        break;
                    }
                    // SR-SEC-06: Only coalesce adjacent segments with identical
                    // protections; never OR PF_R data into PF_R|PF_X code.
                    VmProt next_prot = (next->p_flags & PF_X) != 0
                        ? (VM_PROT_READ | VM_PROT_EXEC) : VM_PROT_READ;
                    if (next_prot != prot) break;

                    uintptr_t next_page_start = 0;
                    uintptr_t next_page_end = 0;
                    if (seg_page_bounds(load_bias, next,
                                        &next_page_start, &next_page_end) < 0) {
                        goto fail;
                    }
                    uint64_t next_file_page_off = page_down_u64(next->p_offset);
                    uint64_t cur_span = (uint64_t)(seg_page_end - seg_page_start);
                    uint64_t expected_file_off = 0;
                    if (__builtin_add_overflow(file_page_off, cur_span,
                                               &expected_file_off)) {
                        break;
                    }
                    if (next_page_start == seg_page_end
                        && next_file_page_off == expected_file_off
                        && file_page_off <= vmo_page_size
                        && (uint64_t)(next_page_end - seg_page_start)
                               <= vmo_page_size - file_page_off) {
                        seg_page_end = next_page_end;
                        i = j;
                    } else {
                        break;
                    }
                }
                size_t seg_page_len = seg_page_end - seg_page_start;
                if (file_page_off > vmo_page_size
                    || (uint64_t)seg_page_len > vmo_page_size - file_page_off) {
                    goto fail;
                }
                int64_t mapped = sys_mmap_raw(
                    (void*)seg_page_start, seg_page_len, prot,
                    VM_MAP_PRIVATE | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                    vmo, file_page_off);
                if (mapped != (int64_t)seg_page_start) goto fail;
                out->segments[out->segment_count++] = (LdsoSegment){
                    .start = seg_page_start,
                    .len = seg_page_len,
                    .prot = seg_prot,
                };
            } else {
                // Non-writable segment with p_memsz > p_filesz: ensure bytes
                // beyond p_vaddr + p_filesz are zero-filled rather than
                // exposing trailing file bytes from the VMO.
                size_t seg_page_len = seg_page_end - seg_page_start;
                uint64_t file_end_va = ph->p_vaddr + ph->p_filesz;
                if (ph->p_filesz == 0U) {
                    int64_t mapped = sys_mmap_raw(
                        (void*)seg_page_start, seg_page_len, prot,
                        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
                            | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                        NEVA_INVALID_HANDLE, 0);
                    if (mapped != (int64_t)seg_page_start) goto fail;
                    out->segments[out->segment_count++] = (LdsoSegment){
                        .start = seg_page_start,
                        .len = seg_page_len,
                        .prot = seg_prot,
                    };
                } else if ((file_end_va & (LDSO_PAGE_SIZE - 1U)) == 0U) {
                    uintptr_t file_end_addr = 0;
                    if (__builtin_add_overflow(load_bias,
                                               (uintptr_t)file_end_va,
                                               &file_end_addr)
                        || file_end_addr <= seg_page_start
                        || file_end_addr > seg_page_end) {
                        goto fail;
                    }
                    size_t file_len = file_end_addr - seg_page_start;
                    if (file_page_off > vmo_page_size
                        || (uint64_t)file_len > vmo_page_size - file_page_off) {
                        goto fail;
                    }
                    int64_t mapped = sys_mmap_raw(
                        (void*)seg_page_start, file_len, prot,
                        VM_MAP_PRIVATE | LDSO_VM_MAP_FIXED
                            | VM_MAP_INHERIT,
                        vmo, file_page_off);
                    if (mapped != (int64_t)seg_page_start) goto fail;
                    out->segments[out->segment_count++] = (LdsoSegment){
                        .start = seg_page_start,
                        .len = file_len,
                        .prot = seg_prot,
                    };
                    if (file_end_addr < seg_page_end) {
                        if (out->segment_count >= LDSO_MAX_SEGMENTS) goto fail;
                        size_t zero_len = seg_page_end - file_end_addr;
                        int64_t zmap = sys_mmap_raw(
                            (void*)file_end_addr, zero_len, prot,
                            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
                                | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                            NEVA_INVALID_HANDLE, 0);
                        if (zmap != (int64_t)file_end_addr) goto fail;
                        out->segments[out->segment_count++] = (LdsoSegment){
                            .start = file_end_addr,
                            .len = zero_len,
                            .prot = seg_prot,
                        };
                    }
                } else {
                    int64_t mapped = sys_mmap_raw(
                        (void*)seg_page_start, seg_page_len,
                        VM_PROT_READ | VM_PROT_WRITE,
                        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS
                            | LDSO_VM_MAP_FIXED | VM_MAP_INHERIT,
                        NEVA_INVALID_HANDLE, 0);
                    if (mapped != (int64_t)seg_page_start) goto fail;
                    out->segments[out->segment_count++] = (LdsoSegment){
                        .start = seg_page_start,
                        .len = seg_page_len,
                        .prot = seg_prot,
                    };
                    uintptr_t dst_va = 0;
                    if (__builtin_add_overflow(load_bias,
                                               (uintptr_t)ph->p_vaddr,
                                               &dst_va)
                        || copy_segment_data(vmo, dst_va, ph->p_offset,
                                             ph->p_filesz) < 0
                        || sys_mprotect((void*)seg_page_start, seg_page_len,
                                        prot) != NEVA_STATUS_OK) {
                        goto fail;
                    }
                }
            }
        }
    }

    if (ld_strchr(path, '/') != NULL) {
        if (ldso_canonicalize_path(path, out->path, sizeof(out->path)) < 0) {
            goto fail;
        }
    } else {
        ld_strlcpy(out->path, path, sizeof(out->path));
    }
    ld_strlcpy(out->soname, ld_basename(out->path), sizeof(out->soname));
    out->has_soname = 0;
    if (ldso_parse_phdrs(out, load_bias, phdrs, hdr.e_phnum) < 0) goto fail;
    release_window_gaps(map_base, map_end, out);
    out->used = 1;
    return 0;

fail:
    if (out->map_base && out->map_end > out->map_base) {
        (void)sys_munmap((void*)out->map_base, out->map_end - out->map_base);
    }
    out->segment_count = 0;
    out->map_base = 0;
    out->map_end = 0;
    return -1;
}
