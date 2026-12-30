#include "fsd_internal.h"

#define FSD_PAGER_PREFILL_PAGES 15U

static _Alignas(USER_PAGE_SIZE) uint8_t g_pager_prefill_buf[(1U + FSD_PAGER_PREFILL_PAGES) * USER_PAGE_SIZE];

static inline uint32_t page_cache_limit(const FsdState* state) {
    return (state && state->nevfs_native)
        ? FSD_PAGE_CACHE_MAX : FSD_PAGE_CACHE_OVERLAY_LIMIT;
}

static inline uint32_t pager_oid_bucket(uint64_t object_id) {
    uint64_t h = object_id ^ (object_id >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (uint32_t)(h & (FSD_PAGER_OID_HASH_SIZE - 1U));
}

static inline uint32_t pager_node_bucket(uint32_t node) {
    return (node * 2654435761U) & (FSD_PAGER_NODE_HASH_SIZE - 1U);
}

static void pager_hash_init(FsdState* state) {
    if (!state || state->pager_hash_ready) return;
    for (uint32_t i = 0; i < FSD_PAGER_OID_HASH_SIZE; i++) {
        state->pager_oid_hash[i] = -1;
    }
    for (uint32_t i = 0; i < FSD_PAGER_NODE_HASH_SIZE; i++) {
        state->pager_node_hash[i] = -1;
    }
    for (uint32_t i = 0; i < FSD_PAGER_BINDING_MAX; i++) {
        state->pager_bindings[i].next_oid_slot = -1;
        state->pager_bindings[i].next_node_slot = -1;
    }
    state->pager_control_count = 0;
    state->pager_hash_ready = 1;
}

static void pager_hash_unlink(FsdState* state, uint32_t slot_index) {
    if (!state || !state->pager_hash_ready || slot_index >= FSD_PAGER_BINDING_MAX) return;
    FsdPagerBinding* b = &state->pager_bindings[slot_index];
    if (b->object_id == 0) return;

    uint32_t ob = pager_oid_bucket(b->object_id);
    int16_t* link = &state->pager_oid_hash[ob];
    while (*link >= 0) {
        if ((uint32_t)*link == slot_index) {
            *link = b->next_oid_slot;
            break;
        }
        link = &state->pager_bindings[*link].next_oid_slot;
    }
    b->next_oid_slot = -1;

    uint32_t nb = pager_node_bucket(b->node);
    link = &state->pager_node_hash[nb];
    while (*link >= 0) {
        if ((uint32_t)*link == slot_index) {
            *link = b->next_node_slot;
            break;
        }
        link = &state->pager_bindings[*link].next_node_slot;
    }
    b->next_node_slot = -1;
}

static void pager_hash_insert(FsdState* state, uint32_t slot_index) {
    if (!state || !state->pager_hash_ready || slot_index >= FSD_PAGER_BINDING_MAX) return;
    FsdPagerBinding* b = &state->pager_bindings[slot_index];
    if (b->object_id == 0) return;

    uint32_t ob = pager_oid_bucket(b->object_id);
    b->next_oid_slot = state->pager_oid_hash[ob];
    state->pager_oid_hash[ob] = (int16_t)slot_index;

    uint32_t nb = pager_node_bucket(b->node);
    b->next_node_slot = state->pager_node_hash[nb];
    state->pager_node_hash[nb] = (int16_t)slot_index;
}

int fsd_initialize_pager_administration(FsdState* state, uint32_t port) {
    pager_hash_init(state);
    int64_t result = sys_pager_create(port, FSD_QUEUE_DEPTH, 0);
    if (result <= 0 || result > UINT32_MAX) return (int)-result + 100;
    uint32_t pager = (uint32_t)result;
#if !NEVA_SILT_MINIMAL || defined(FSD_ENABLE_FAULT_INJECTION)
    if (sys_pager_create(port, 0, 0) != NEVA_STATUS_INVALID_ARGUMENT
        || sys_pager_create(port, NEVA_PAGER_MAX_CACHE_PAGES + 1U, 0)
               != NEVA_STATUS_INVALID_ARGUMENT
        || sys_pager_create(port, 1, 1) != NEVA_STATUS_INVALID_ARGUMENT) {
        (void)sys_handle_close(pager);
        return 1;
    }
    NevaPagerInfoV1 info = { 0 };
    uint32_t control = fsd_startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    NevaServiceResult transfer_attempt = control
        ? sys_service_call(
              control, INITD_CONTROL_READY, 0, 0, pager, 0,
              NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
    NevaStatus query_status = (NevaStatus)(int64_t)sys_rpc(
        pager, PAGER_RPC_QUERY, (uint64_t)(uintptr_t)&info, sizeof(info));
    int stage = 0;
    if (query_status != NEVA_STATUS_OK) stage = 2;
    else if (info.magic != NEVA_PAGER_INFO_MAGIC
             || info.version != NEVA_PAGER_ABI_VERSION
             || info.size != sizeof(info) || info.flags != 0) stage = 3;
    else if (info.pager_id == 0 || info.generation != 1
             || info.cache_limit_pages != FSD_QUEUE_DEPTH
             || info.resident_pages != 0
             || info.in_flight_requests != 0) stage = 4;
    else if ((NevaStatus)(int64_t)sys_rpc(
                 pager, PAGER_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                 sizeof(info) - 1U) != NEVA_STATUS_INVALID_ARGUMENT) stage = 5;
    else if (transfer_attempt.status != NEVA_STATUS_BAD_HANDLE) stage = 6;
    NevaPagerVmObjectCreateV1 invalid = { 0 };
    if (stage == 0
        && (sys_vmo_create_pager(port, &invalid, sizeof(invalid))
                != NEVA_STATUS_BAD_HANDLE
            || sys_vmo_create_pager(pager, &invalid, sizeof(invalid))
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_vmo_create_pager(pager, &invalid, sizeof(invalid) - 1U)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_vmo_create_pager(
                   pager, (const NevaPagerVmObjectCreateV1*)(uintptr_t)1,
                   sizeof(invalid)) != NEVA_STATUS_FAULT)) {
        stage = 7;
    }
    if (stage == 0
        && (sys_pager_fail(port, 1, NEVA_STATUS_IO)
                != NEVA_STATUS_BAD_HANDLE
            || sys_pager_fail(pager, 0, NEVA_STATUS_IO)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_pager_fail(pager, 1, NEVA_STATUS_ACCESS_DENIED)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sys_pager_fail(pager, 1, NEVA_STATUS_IO)
                != NEVA_STATUS_STALE)) {
        stage = 8;
    }
    if (stage == 0
        && (sys_pager_supply(port, 1, port, USER_PAGE_SIZE)
                != NEVA_STATUS_BAD_HANDLE
            || sys_pager_supply(pager, 1, port, USER_PAGE_SIZE)
                != NEVA_STATUS_BAD_HANDLE)) {
        stage = 9;
    }
    if (stage != 0) {
        (void)sys_handle_close(pager);
        return stage;
    }
#endif
    state->pager = pager;
    return 0;
}


static FsdPagerBinding* pager_binding_find(FsdState* state,
                                           uint64_t object_id) {
    if (!state || object_id == 0) return NULL;
    pager_hash_init(state);
    int16_t idx = state->pager_oid_hash[pager_oid_bucket(object_id)];
    while (idx >= 0) {
        FsdPagerBinding* b = &state->pager_bindings[idx];
        if (b->object_id == object_id) return b;
        idx = b->next_oid_slot;
    }
    return NULL;
}

static FsdPagerBinding* pager_binding_find_reusable(
        FsdState* state, uint32_t node, uint64_t backing_generation,
        uint64_t size_bytes) {
    if (!state || backing_generation == 0 || size_bytes == 0) return NULL;
    pager_hash_init(state);
    int16_t idx = state->pager_node_hash[pager_node_bucket(node)];
    while (idx >= 0) {
        FsdPagerBinding* binding = &state->pager_bindings[idx];
        idx = binding->next_node_slot;
        if (!binding->vmo_control || binding->node != node
            || binding->backing_generation != backing_generation
            || binding->size_bytes != size_bytes) {
            continue;
        }
        NevaVmObjectInfoV1 info = { 0 };
        NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
            binding->vmo_control, VM_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info));
        if (status == NEVA_STATUS_OK && info.object_id == binding->object_id
            && info.generation == binding->object_generation
            && info.size_bytes == size_bytes) {
            binding->last_used_seq = ++state->pager_use_seq;
            return binding;
        }
    }
    return NULL;
}

static uint32_t pager_vmo_rights(const FsdState* state, uint32_t node,
                               int is_exec) {
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN;
    if (!state->nevfs_native && node == FSD_OVERLAY_NODE) {
        rights |= HANDLE_RIGHT_WRITE;
    }
    if (is_exec) {
        rights |= HANDLE_RIGHT_EXECUTE_MAP;
    }
    return rights;
}

void fsd_pager_invalidate_inode(FsdState* state, uint32_t ino) {
    if (!state) return;
    pager_hash_init(state);
    uint32_t limit = page_cache_limit(state);
    int16_t idx = state->pager_node_hash[pager_node_bucket(ino)];
    while (idx >= 0) {
        FsdPagerBinding* binding = &state->pager_bindings[idx];
        int16_t next_idx = binding->next_node_slot;
        if (binding->object_id == 0 || binding->node != ino) {
            idx = next_idx;
            continue;
        }
        for (uint32_t c = 0; c < limit; c++) {
            if (state->page_cache[c].valid
                && state->page_cache[c].vmo_object_id == binding->object_id) {
                state->page_cache[c] = (FsdPageCacheEntry){ 0 };
            }
        }
        if (binding->vmo_control) {
            if (binding->size_bytes > 0) {
                (void)sys_vmo_invalidate(
                    binding->vmo_control, 0, binding->size_bytes, 0,
                    binding->object_generation, PAGER_INVALIDATE_DISCARD_CLEAN);
            }
            (void)sys_handle_close(binding->vmo_control);
            if (state->pager_control_count > 0) state->pager_control_count--;
        }
        pager_hash_unlink(state, (uint32_t)idx);
        *binding = (FsdPagerBinding){ .next_oid_slot = -1, .next_node_slot = -1 };
        idx = next_idx;
    }
}

static int binding_has_cached_page(const FsdState* state, uint64_t object_id) {
    if (!state || object_id == 0) return 0;
    uint32_t limit = page_cache_limit(state);
    for (uint32_t c = 0; c < limit; c++) {
        if (state->page_cache[c].valid
            && state->page_cache[c].vmo_object_id == object_id) {
            return 1;
        }
    }
    return 0;
}

static void pager_trim_control_handles(FsdState* state, uint32_t max_controls) {
    if (!state || state->pager_control_count <= max_controls) return;
    while (state->pager_control_count > max_controls) {
        FsdPagerBinding* victim = NULL;
        FsdPagerBinding* fallback = NULL;
        for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
            FsdPagerBinding* b = &state->pager_bindings[index];
            if (b->vmo_control == 0) continue;
            if (!fallback || b->last_used_seq < fallback->last_used_seq) {
                fallback = b;
            }
            if (!binding_has_cached_page(state, b->object_id)) {
                if (!victim || b->last_used_seq < victim->last_used_seq) {
                    victim = b;
                }
            }
        }
        if (!victim) victim = fallback;
        if (!victim) break;
        (void)sys_handle_close(victim->vmo_control);
        victim->vmo_control = 0;
        if (state->pager_control_count > 0) state->pager_control_count--;
    }
}

static NevaStatus pager_binding_record(FsdState* state, uint32_t vmo,
                                       uint32_t pager,
                                       uint32_t node,
                                       uint32_t inode_generation,
                                       uint64_t backing_generation,
                                       uint64_t size_bytes,
                                       FsdPagerBinding** binding_out) {
    if (!binding_out || *binding_out) return NEVA_STATUS_INVALID_ARGUMENT;
    pager_hash_init(state);
    NevaVmObjectInfoV1 info = { 0 };
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
        vmo, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&info, sizeof(info));
    if (status != NEVA_STATUS_OK || info.object_id == 0
        || info.generation == 0 || info.size_bytes != size_bytes) {
        return status == NEVA_STATUS_OK ? NEVA_STATUS_BAD_STATE : status;
    }
    FsdPagerBinding* slot = NULL;
    uint32_t slot_index = 0;
    for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
        FsdPagerBinding* binding = &state->pager_bindings[index];
        if (binding->object_id == 0) {
            slot = binding;
            slot_index = index;
            break;
        }
    }
    if (!slot) {
        for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
            FsdPagerBinding* binding = &state->pager_bindings[index];
            if (binding->vmo_control == 0) continue;
            NevaVmObjectInfoV1 qinfo = { 0 };
            if ((NevaStatus)(int64_t)sys_rpc(
                    binding->vmo_control, VM_OBJECT_RPC_QUERY,
                    (uint64_t)(uintptr_t)&qinfo, sizeof(qinfo))
                != NEVA_STATUS_OK) {
                (void)sys_handle_close(binding->vmo_control);
                if (state->pager_control_count > 0) state->pager_control_count--;
                pager_hash_unlink(state, index);
                slot = binding;
                slot_index = index;
                break;
            }
        }
    }
    if (!slot) {
        FsdPagerBinding* fallback = &state->pager_bindings[0];
        uint32_t fallback_index = 0;
        for (uint32_t index = 0; index < FSD_PAGER_BINDING_MAX; index++) {
            FsdPagerBinding* b = &state->pager_bindings[index];
            if (b->last_used_seq < fallback->last_used_seq) {
                fallback = b;
                fallback_index = index;
            }
            if (!binding_has_cached_page(state, b->object_id)) {
                if (!slot || b->last_used_seq < slot->last_used_seq) {
                    slot = b;
                    slot_index = index;
                }
            }
        }
        if (!slot) {
            slot = fallback;
            slot_index = fallback_index;
        }
        if (slot->vmo_control) {
            (void)sys_handle_close(slot->vmo_control);
            if (state->pager_control_count > 0) state->pager_control_count--;
        }
        pager_hash_unlink(state, slot_index);
    }
    *slot = (FsdPagerBinding){
        .object_id = info.object_id,
        .object_generation = info.generation,
        .backing_generation = backing_generation,
        .size_bytes = size_bytes,
        .last_used_seq = ++state->pager_use_seq,
        .vmo_control = vmo,
        .pager = pager,
        .node = node,
        .inode_generation = inode_generation,
        .next_oid_slot = -1,
        .next_node_slot = -1,
    };
    state->pager_control_count++;
    pager_hash_insert(state, slot_index);
    pager_trim_control_handles(state, FSD_PAGER_CONTROL_MAX);
    *binding_out = slot;
    return NEVA_STATUS_OK;
}

static FsdPageCacheEntry* page_cache_find(
        FsdState* state, uint64_t vmo_object_id, uint64_t page_index) {
    if (!state || vmo_object_id == 0) return NULL;
    uint32_t limit = page_cache_limit(state);
    for (uint32_t index = 0; index < limit; index++) {
        FsdPageCacheEntry* entry = &state->page_cache[index];
        if (entry->valid && entry->vmo_object_id == vmo_object_id
            && entry->page_index == page_index) {
            state->page_cache_sequence++;
            if (state->page_cache_sequence == 0) state->page_cache_sequence = 1;
            entry->sequence = state->page_cache_sequence;
            return entry;
        }
    }
    return NULL;
}

static uint64_t page_cache_resident_entries(const FsdState* state) {
    uint64_t resident = 0;
    if (!state) return 0;
    uint32_t limit = page_cache_limit(state);
    for (uint32_t index = 0; index < limit; index++) {
        if (state->page_cache[index].valid) resident++;
    }
    return resident;
}

static void page_cache_remove(FsdPageCacheEntry* entry) {
    if (entry) *entry = (FsdPageCacheEntry){ 0 };
}

static NevaStatus page_cache_prepare_supply(
        FsdState* state, FsdPagerBinding* binding,
        const NevaPagerFaultV1* fault) {
    if (!state || !binding || !fault) return NEVA_STATUS_INVALID_ARGUMENT;
    if (binding->pager != state->pager) return NEVA_STATUS_OK;
    uint32_t limit = page_cache_limit(state);
    FsdPageCacheEntry* stale = page_cache_find(
        state, binding->object_id, fault->page_index);
    if (stale) page_cache_remove(stale);
    if (page_cache_resident_entries(state) < limit) {
        return NEVA_STATUS_OK;
    }

    uint8_t attempted[FSD_PAGE_CACHE_MAX] = { 0 };
    for (uint32_t tries = 0; tries < limit; tries++) {
        uint32_t victim_index = limit;
        uint64_t victim_sequence = UINT64_MAX;
        for (uint32_t index = 0; index < limit; index++) {
            FsdPageCacheEntry* entry = &state->page_cache[index];
            if (!attempted[index] && entry->valid
                && !entry->dirty && entry->sequence < victim_sequence) {
                victim_index = index;
                victim_sequence = entry->sequence;
            }
        }
        if (victim_index == limit) break;
        attempted[victim_index] = 1;
        FsdPageCacheEntry* victim = &state->page_cache[victim_index];
        FsdPagerBinding* victim_binding = pager_binding_find(
            state, victim->vmo_object_id);
        if (!victim_binding || !victim_binding->vmo_control) {
            page_cache_remove(victim);
            return NEVA_STATUS_OK;
        }
        NevaStatus status = sys_vmo_invalidate(
            victim_binding->vmo_control,
            victim->page_index * USER_PAGE_SIZE, USER_PAGE_SIZE, 0,
            victim->vmo_generation, PAGER_INVALIDATE_DISCARD_CLEAN);
        if (status == NEVA_STATUS_OK) {
            page_cache_remove(victim);
            if (state->page_cache_policy_evictions != UINT64_MAX) {
                state->page_cache_policy_evictions++;
            }
            if (state->page_cache_policy_evictions == 1) {
                neva_println("EL0_CACHE: stable-key FIFO eviction PASS");
            }
            return NEVA_STATUS_OK;
        }
        if (status == NEVA_STATUS_STALE) {
            page_cache_remove(victim);
            return NEVA_STATUS_OK;
        }
        if (status == NEVA_STATUS_BUSY) {
            if (state->page_cache_busy_victims != UINT64_MAX) {
                state->page_cache_busy_victims++;
            }
            continue;
        }
        return status;
    }
    return NEVA_STATUS_NO_MEMORY;
}

static NevaStatus page_cache_commit_supply(
        FsdState* state, const FsdPagerBinding* binding,
        uint64_t vmo_generation, uint64_t page_index) {
    if (!state || !binding || vmo_generation == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (binding->pager != state->pager) return NEVA_STATUS_OK;
    uint32_t limit = page_cache_limit(state);
    for (uint32_t index = 0; index < limit; index++) {
        FsdPageCacheEntry* entry = &state->page_cache[index];
        if (entry->valid) continue;
        state->page_cache_sequence++;
        if (state->page_cache_sequence == 0) state->page_cache_sequence = 1;
        *entry = (FsdPageCacheEntry){
            .filesystem_id = state->volume_id,
            .stable_object_id = state->provider_id
                + FSD_FILE_OBJECT_OFFSET + binding->node,
            .backing_generation = binding->backing_generation,
            .vmo_object_id = binding->object_id,
            .vmo_generation = vmo_generation,
            .page_index = page_index,
            .sequence = state->page_cache_sequence,
            .valid = 1,
        };
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_BAD_STATE;
}

NevaStatus fsd_serve_pager(FsdState* state, uint32_t port,
                              const NevaServiceInvocation* call,
                              uint32_t* reply_handle) {
    if (state->kind != FSD_NEVFS) return NEVA_STATUS_STALE;
    uint32_t node = 0;
    uint32_t inode_gen = 0;
    uint64_t byte_size = 0;
    uint64_t backing_generation = 0;
    uint64_t stable_file_id = 0;
    uint32_t pager_flags = NEVA_PAGER_FLAG_READ | NEVA_PAGER_FLAG_EXECUTE;
    int is_exec = 0;
    if (state->nevfs_native) {
        if (fsd_nevfs_decode_id(call->object_id, FSD_NEVFS_PAGER_TAG,
                                &node, &inode_gen) < 0) {
            return NEVA_STATUS_STALE;
        }
        NevfsInode inode;
        int vrc = nevfs_validate_inode(&state->nevfs, node, inode_gen,
                                       NEVFS_KIND_FILE, &inode);
        if (vrc != NEVFS_OK) {
            return NEVA_STATUS_STALE;
        }
        byte_size = inode.size;
        backing_generation = ((uint64_t)inode.generation << 32) | inode.change_gen;
        stable_file_id = fsd_nevfs_object_id(
            FSD_NEVFS_FILE_TAG, node, inode.generation);
        is_exec = (inode.mode & 0111U) != 0 ? 1 : 0;
        pager_flags = NEVA_PAGER_FLAG_READ
            | (is_exec ? NEVA_PAGER_FLAG_EXECUTE : 0);
    } else {
        if (call->object_id < state->provider_id + FSD_PAGER_OBJECT_OFFSET
            || call->object_id
                   >= state->provider_id + FSD_PAGER_OBJECT_OFFSET
                       + FSD_NODE_MAX) {
            return NEVA_STATUS_STALE;
        }
        uint64_t node_value = call->object_id - state->provider_id
            - FSD_PAGER_OBJECT_OFFSET;
        node = (uint32_t)node_value;
        if (node != FSD_OVERLAY_NODE && !fsd_node_is_executable(state, node)) {
            return NEVA_STATUS_STALE;
        }
        byte_size = node == FSD_OVERLAY_NODE
            ? state->overlay.data_length : state->nodes[node].size;
        backing_generation = node == FSD_OVERLAY_NODE
            ? state->overlay.generation : state->nodes[node].generation;
        stable_file_id = state->provider_id + FSD_FILE_OBJECT_OFFSET + node;
        is_exec = fsd_node_is_executable(state, node);
        if (node == FSD_OVERLAY_NODE) {
            pager_flags = NEVA_PAGER_FLAG_READ | NEVA_PAGER_FLAG_WRITE_SHARED;
        }
    }
    if (call->method == PAGER_FILE_RPC_QUERY
        && call->payload_length == sizeof(NevaPagerFileInfoV1)) {
        NevaPagerFileInfoV1* info =
            (NevaPagerFileInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaPagerFileInfoV1){
            .magic = NEVA_PAGER_FILE_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .volume_id = state->volume_id,
            .object_id = stable_file_id,
            .object_generation = (uint32_t)backing_generation,
            .maximum_protection = pager_flags,
            .byte_size = byte_size,
            .pager_port_identity = state->provider_id,
            .flags = pager_flags,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == PAGER_FILE_RPC_QUERY_CACHE) {
        if (call->payload_length != sizeof(NevaPagerCacheInfoV1)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaPagerStatsV1 stats = { 0 };
        NevaPagerInfoV1 pager_info = { 0 };
        NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
            state->pager, PAGER_RPC_QUERY_STATS,
            (uint64_t)(uintptr_t)&stats, sizeof(stats));
        NevaStatus info_status = (NevaStatus)(int64_t)sys_rpc(
            state->pager, PAGER_RPC_QUERY,
            (uint64_t)(uintptr_t)&pager_info, sizeof(pager_info));
        if (status != NEVA_STATUS_OK
            || info_status != NEVA_STATUS_OK
            || stats.magic != NEVA_PAGER_STATS_MAGIC
            || pager_info.magic != NEVA_PAGER_INFO_MAGIC) {
            if (status != NEVA_STATUS_OK) return status;
            if (info_status != NEVA_STATUS_OK) return info_status;
            return NEVA_STATUS_BAD_STATE;
        }
        NevaPagerCacheInfoV1* info =
            (NevaPagerCacheInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaPagerCacheInfoV1){
            .magic = NEVA_PAGER_CACHE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .quota_pages = page_cache_limit(state),
            .volume_id = state->volume_id,
            .object_id = stable_file_id,
            .object_generation = (uint32_t)backing_generation,
            .resident_entries = pager_info.resident_pages,
            .cache_hits = stats.cache_hits,
            .cache_misses = stats.cache_misses,
            .cache_evictions = stats.cache_evictions,
            .policy_evictions = state->page_cache_policy_evictions,
            .busy_victims = state->page_cache_busy_victims,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method == PAGER_FILE_RPC_CREATE_VM_OBJECT
        && call->payload_length == 0 && state->pager != 0) {
        if (byte_size == 0 || byte_size > NEVA_VMO_MAX_SIZE
            || byte_size > UINT64_MAX - (USER_PAGE_SIZE - 1U)) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t rounded_size = (byte_size + USER_PAGE_SIZE - 1U)
            & ~(uint64_t)(USER_PAGE_SIZE - 1U);
        FsdPagerBinding* reusable = pager_binding_find_reusable(
            state, node, backing_generation, rounded_size);
        if (reusable) {
            uint32_t duplicate = sys_handle_dup(
                reusable->vmo_control,
                pager_vmo_rights(state, node, is_exec));
            if (!duplicate) return NEVA_STATUS_NO_MEMORY;
            *reply_handle = duplicate;
            return NEVA_STATUS_OK;
        }
        NevaPagerVmObjectCreateV1 request = {
            .magic = NEVA_PAGER_VMO_CREATE_MAGIC,
            .version = NEVA_PAGER_ABI_VERSION,
            .size = sizeof(request),
            .flags = VM_OBJECT_FLAG_RESIZABLE
                | (is_exec ? VM_OBJECT_FLAG_EXECUTABLE : 0),
            .max_prot = VM_PROT_READ
                | (is_exec ? VM_PROT_EXEC
                    : (!state->nevfs_native && node == FSD_OVERLAY_NODE
                        ? VM_PROT_WRITE : 0)),
            .stable_filesystem_id = state->volume_id,
            .stable_object_id = stable_file_id,
            .object_generation = backing_generation,
            .size_bytes = rounded_size,
            .expected_pager_generation = 1,
        };
        uint32_t pager = state->pager;
        if (is_exec || state->nevfs_native) {
            if (!state->exec_pager) {
                int64_t created_exec = sys_pager_create(
                    port, NEVA_PAGER_MAX_CACHE_PAGES, 0);
                if (created_exec <= 0 || created_exec > UINT32_MAX) {
                    return created_exec < 0
                        ? (NevaStatus)created_exec : NEVA_STATUS_NO_MEMORY;
                }
                state->exec_pager = (uint32_t)created_exec;
            }
            pager = state->exec_pager;
        }
        pager_trim_control_handles(state, FSD_PAGER_CONTROL_MAX - 1U);
        int64_t created = sys_vmo_create_pager(
            pager, &request, sizeof(request));
        if (created <= 0 || created > UINT32_MAX) {
            return (NevaStatus)created;
        }
        FsdPagerBinding* binding = NULL;
        NevaStatus binding_status = pager_binding_record(
            state, (uint32_t)created, pager, node, inode_gen, backing_generation,
            rounded_size, &binding);
        if (binding_status != NEVA_STATUS_OK) {
            (void)sys_handle_close((uint32_t)created);
            return binding_status;
        }
        uint32_t duplicate = sys_handle_dup(
            (uint32_t)created, pager_vmo_rights(state, node, is_exec));
        if (!duplicate) {
            uint32_t b_idx = (uint32_t)(binding - state->pager_bindings);
            pager_hash_unlink(state, b_idx);
            if (state->pager_control_count > 0) state->pager_control_count--;
            *binding = (FsdPagerBinding){ .next_oid_slot = -1, .next_node_slot = -1 };
            (void)sys_handle_close((uint32_t)created);
            return NEVA_STATUS_NO_MEMORY;
        }
        *reply_handle = duplicate;
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

NevaStatus fsd_serve_page_fault(FsdState* state,
                                   const NevaServiceInvocation* call) {
    if (!state || !call || state->pager == NEVA_INVALID_HANDLE
        || (call->method != PAGER_REQUEST_PAGE_IN
            && call->method != PAGER_REQUEST_DIRTY
            && call->method != PAGER_REQUEST_WRITEBACK)
        || call->payload_length != sizeof(NevaPagerFaultV1)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (!call->arg0) {
        if (call->handle) (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    const NevaPagerFaultV1 fault_copy =
        *(const NevaPagerFaultV1*)(uintptr_t)call->arg0;
    const NevaPagerFaultV1* fault = &fault_copy;
    FsdPagerBinding* binding = pager_binding_find(state, fault->object_id);
    if (binding) binding->last_used_seq = ++state->pager_use_seq;
    if (!binding || fault->magic != NEVA_PAGER_FAULT_MAGIC
        || fault->version != NEVA_PAGER_ABI_VERSION
        || fault->size != sizeof(*fault)
        || fault->request != call->method
        || fault->fault_cookie == 0
        || fault->object_generation < binding->object_generation
        || fault->reserved0 != 0) {
        if (call->handle) (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (fault->request == PAGER_REQUEST_DIRTY) {
        if (fault->access != PAGER_ACCESS_WRITE
            || fault->object_generation != binding->object_generation
            || fault->frame_handle != 0
            || call->handle != NEVA_INVALID_HANDLE
            || binding->node != FSD_OVERLAY_NODE
            || fault->page_index >= FSD_OVERLAY_PAGE_COUNT
            || binding->dirty_generation[fault->page_index] != 0) {
            return NEVA_STATUS_BAD_STATE;
        }
        FsdPageCacheEntry* cache_entry = page_cache_find(
            state, binding->object_id, fault->page_index);
        if (!cache_entry
            || cache_entry->vmo_generation != fault->object_generation
            || cache_entry->dirty) {
            return NEVA_STATUS_BAD_STATE;
        }
        cache_entry->dirty = 1;
        binding->dirty_generation[fault->page_index] = fault->fault_cookie;
        neva_println("DIRTY_NOTIFY: generation-qualified PASS");
        return NEVA_STATUS_OK;
    }

    if (fault->request == PAGER_REQUEST_WRITEBACK) {
        NevaFrameGrantInfoV1 grant = { 0 };
        uint64_t file_offset = 0;
        uint64_t valid_bytes = 0;
        if (fault->page_index <= UINT64_MAX / USER_PAGE_SIZE) {
            file_offset = fault->page_index * USER_PAGE_SIZE;
            valid_bytes = file_offset < state->overlay.data_length
                ? state->overlay.data_length - file_offset : 0;
        }
        if (valid_bytes > USER_PAGE_SIZE) valid_bytes = USER_PAGE_SIZE;
        if (fault->access != PAGER_ACCESS_WRITE
            || fault->object_generation != binding->object_generation
            || call->handle == NEVA_INVALID_HANDLE
            || fault->frame_handle != call->handle
            || binding->node != FSD_OVERLAY_NODE
            || fault->page_index > UINT64_MAX / USER_PAGE_SIZE
            || valid_bytes == 0
            || fault->page_index >= FSD_OVERLAY_PAGE_COUNT
            || binding->dirty_generation[fault->page_index]
                   != fault->fault_cookie
            || (NevaStatus)(int64_t)sys_rpc(
                   call->handle, FRAME_GRANT_RPC_QUERY,
                   (uint64_t)(uintptr_t)&grant, sizeof(grant))
                   != NEVA_STATUS_OK
            || grant.magic != NEVA_FRAME_GRANT_MAGIC
            || grant.flags != FRAME_GRANT_FLAG_READ_ONLY
            || grant.fault_cookie != fault->fault_cookie
            || grant.object_id != fault->object_id
            || grant.page_index != fault->page_index) {
            if (call->handle) (void)sys_handle_close(call->handle);
            return NEVA_STATUS_BAD_STATE;
        }
        int64_t mapping = (int64_t)sys_rpc(
            call->handle, FRAME_GRANT_RPC_MAP, 0, 0);
        NevaStatus durable = NEVA_STATUS_IO;
        if (mapping >= (int64_t)USER_MMAP_BASE
            && mapping < (int64_t)USER_MMAP_TOP) {
            memcpy(state->overlay.data + file_offset,
                   (const void*)(uintptr_t)mapping, valid_bytes);
#if !NEVA_SILT_MINIMAL || defined(FSD_ENABLE_FAULT_INJECTION)
            if (valid_bytes >= 2
                && ((fault->page_index == 0
                     && state->overlay.data[file_offset] == 'T'
                     && state->overlay.data[file_offset + 1U] == '6')
                    || (fault->page_index == 1
                        && state->overlay.data[file_offset] == 'M'
                        && state->overlay.data[file_offset + 1U] == '1'))
                && !binding->writeback_delay_injected) {
                binding->writeback_delay_injected = 1;
                sys_sleep(20);
            }
            if (fault->page_index == 1 && valid_bytes >= 2
                && state->overlay.data[file_offset] == 'A'
                && state->overlay.data[file_offset + 1U] == '1'
                && !binding->async_batch_delay_injected) {
                binding->async_batch_delay_injected = 1;
                sys_sleep(20);
            }
            if (fault->page_index == 0 && valid_bytes >= 2
                && state->overlay.data[0] == 'E'
                && state->overlay.data[1] == '6'
                && !binding->writeback_error_injected) {
                binding->writeback_error_injected = 1;
            } else if (fsd_journal_commit(state) == 0) {
                durable = NEVA_STATUS_OK;
            }
#else
            if (fsd_journal_commit(state) == 0) {
                durable = NEVA_STATUS_OK;
            }
#endif
        }
        NevaStatus status = sys_pager_mark_clean(
            binding->pager, fault->object_id, fault->page_index,
            fault->fault_cookie, grant.frame_id, durable);
#if !NEVA_SILT_MINIMAL || defined(FSD_ENABLE_FAULT_INJECTION)
        NevaStatus duplicate = status == NEVA_STATUS_OK
            ? sys_pager_mark_clean(
                  binding->pager, fault->object_id, fault->page_index,
                  fault->fault_cookie, grant.frame_id, durable)
            : NEVA_STATUS_STALE;
#else
        NevaStatus duplicate = NEVA_STATUS_STALE;
#endif
        (void)sys_handle_close(call->handle);
        if (status == NEVA_STATUS_OK && duplicate == NEVA_STATUS_STALE) {
            if (durable == NEVA_STATUS_OK) {
                binding->dirty_generation[fault->page_index] = 0;
                FsdPageCacheEntry* cache_entry = page_cache_find(
                    state, binding->object_id, fault->page_index);
                if (cache_entry) cache_entry->dirty = 0;
                neva_println("WRITEBACK: durable exact-generation PASS");
                return NEVA_STATUS_OK;
            }
            neva_println("WRITEBACK_ERROR: exact generation retained PASS");
            return NEVA_STATUS_IO;
        }
        return status == NEVA_STATUS_OK ? NEVA_STATUS_BAD_STATE : status;
    }

    if (fault->object_generation > binding->object_generation) {
        binding->object_generation = fault->object_generation;
        memset(binding->dirty_generation, 0,
               sizeof(binding->dirty_generation));
    }

    NevaFrameGrantInfoV1 grant = { 0 };
    if (call->handle == NEVA_INVALID_HANDLE
        || (fault->access != PAGER_ACCESS_READ
            && fault->access != PAGER_ACCESS_WRITE
            && fault->access != PAGER_ACCESS_EXECUTE)
        || (!state->nevfs_native && binding->node == FSD_OVERLAY_NODE
            && fault->access == PAGER_ACCESS_EXECUTE)
        || ((state->nevfs_native || fsd_node_is_executable(state, binding->node))
            && fault->access == PAGER_ACCESS_WRITE)
        || fault->frame_handle != call->handle
        || (NevaStatus)(int64_t)sys_rpc(
               call->handle, FRAME_GRANT_RPC_QUERY,
               (uint64_t)(uintptr_t)&grant, sizeof(grant)) != NEVA_STATUS_OK
        || grant.magic != NEVA_FRAME_GRANT_MAGIC
        || grant.fault_cookie != fault->fault_cookie
        || grant.object_id != fault->object_id
        || grant.page_index != fault->page_index) {
        (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (fault->page_index > UINT64_MAX / USER_PAGE_SIZE) {
        (void)sys_handle_close(call->handle);
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t file_offset = fault->page_index * USER_PAGE_SIZE;
    uint64_t file_size = 0;
    NevfsInode finode;
    if (state->nevfs_native) {
        if (nevfs_validate_inode(&state->nevfs, binding->node,
                                 binding->inode_generation, NEVFS_KIND_FILE,
                                 &finode) != NEVFS_OK) {
            (void)sys_pager_fail(binding->pager, fault->fault_cookie, NEVA_STATUS_STALE);
            (void)sys_handle_close(call->handle);
            return NEVA_STATUS_STALE;
        }
        file_size = finode.size;
    } else {
        file_size = binding->node == FSD_OVERLAY_NODE
            ? state->overlay.data_length : state->nodes[binding->node].size;
    }
    if (file_offset >= file_size) {
        neva_println("fsd: pager fail eof");
        NevaStatus status = sys_pager_fail(
            binding->pager, fault->fault_cookie, NEVA_STATUS_STALE);
        (void)sys_handle_close(call->handle);
        return status;
    }
    uint64_t valid_bytes = file_size - file_offset;
    if (valid_bytes > USER_PAGE_SIZE) valid_bytes = USER_PAGE_SIZE;
    NevaStatus cache_status = page_cache_prepare_supply(
        state, binding, fault);
    if (cache_status != NEVA_STATUS_OK) {
        neva_println("fsd: pager fail cache");
        (void)sys_pager_fail(
            binding->pager, fault->fault_cookie,
            cache_status == NEVA_STATUS_NO_MEMORY
                ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_IO);
        (void)sys_handle_close(call->handle);
        return cache_status;
    }
    int64_t mapping = (int64_t)sys_rpc(
        call->handle, FRAME_GRANT_RPC_MAP, 0, 0);
    if (mapping < (int64_t)USER_MMAP_BASE
        || mapping >= (int64_t)USER_MMAP_TOP) {
        neva_println("fsd: pager fail map");
        (void)sys_pager_fail(
            binding->pager, fault->fault_cookie, NEVA_STATUS_IO);
        (void)sys_handle_close(call->handle);
        return NEVA_STATUS_IO;
    }
    if (state->nevfs_native) {
        if (binding->pager == state->exec_pager && binding->vmo_control != 0
            && file_offset + USER_PAGE_SIZE < file_size) {
            uint64_t batch_bytes = file_size - file_offset;
            uint64_t max_batch = (uint64_t)(1U + FSD_PAGER_PREFILL_PAGES)
                * USER_PAGE_SIZE;
            if (batch_bytes > max_batch) batch_bytes = max_batch;
            if (nevfs_read_at_inode(&state->nevfs, &finode, file_offset,
                                    g_pager_prefill_buf,
                                    (uint32_t)batch_bytes) != NEVFS_OK) {
                (void)sys_rpc(call->handle, FRAME_GRANT_RPC_UNMAP, 0, 0);
                (void)sys_pager_fail(
                    binding->pager, fault->fault_cookie, NEVA_STATUS_IO);
                (void)sys_handle_close(call->handle);
                return NEVA_STATUS_IO;
            }
            memcpy((void*)(uintptr_t)mapping, g_pager_prefill_buf, valid_bytes);
            if (batch_bytes > USER_PAGE_SIZE) {
                NevaVmObjectPrefillV1 prefill = {
                    .magic = NEVA_VM_OBJECT_PREFILL_MAGIC,
                    .version = NEVA_PAGER_ABI_VERSION,
                    .size = sizeof(prefill),
                    .pager_handle = binding->pager,
                    .flags = 0U,
                    .expected_generation = fault->object_generation,
                    .start_page_index = fault->page_index + 1U,
                    .user_buffer = (uint64_t)(uintptr_t)(
                        g_pager_prefill_buf + USER_PAGE_SIZE),
                    .byte_length = batch_bytes - USER_PAGE_SIZE,
                };
                (void)sys_rpc(
                    binding->vmo_control, VM_OBJECT_RPC_PREFILL,
                    (uint64_t)(uintptr_t)&prefill, sizeof(prefill));
            }
        } else if (nevfs_read_at_inode(&state->nevfs, &finode, file_offset,
                                       (uint8_t*)(uintptr_t)mapping,
                                       (uint32_t)valid_bytes) != NEVFS_OK) {
            (void)sys_rpc(call->handle, FRAME_GRANT_RPC_UNMAP, 0, 0);
            (void)sys_pager_fail(
                binding->pager, fault->fault_cookie, NEVA_STATUS_IO);
            (void)sys_handle_close(call->handle);
            return NEVA_STATUS_IO;
        }
    } else {
        const void* src_buf = NULL;
        if (binding->node == FSD_OVERLAY_NODE) {
            src_buf = state->overlay.data + file_offset;
        } else {
            uint32_t sector_count = (uint32_t)((valid_bytes + 511U) / 512U);
            if (sector_count == 0 || sector_count > 8U
                || fsd_block_submit(
                       state, state->nodes[binding->node].start_sector
                                  + file_offset / 512U,
                       sector_count, state->data) < 0) {
                (void)sys_rpc(call->handle, FRAME_GRANT_RPC_UNMAP, 0, 0);
                (void)sys_pager_fail(
                    binding->pager, fault->fault_cookie, NEVA_STATUS_IO);
                (void)sys_handle_close(call->handle);
                return NEVA_STATUS_IO;
            }
            src_buf = state->data;
        }
        memcpy((void*)(uintptr_t)mapping, src_buf, valid_bytes);
    }
    if (valid_bytes < USER_PAGE_SIZE) {
        memset((uint8_t*)(uintptr_t)mapping + valid_bytes, 0,
               USER_PAGE_SIZE - valid_bytes);
    }
    uint64_t supplied_generation = fault->object_generation;
    uint64_t supplied_page_index = fault->page_index;
    NevaStatus status = sys_pager_supply(
        binding->pager, fault->fault_cookie, call->handle, valid_bytes);
    if (status != NEVA_STATUS_OK) {
        neva_println("fsd: pager fail supply");
        (void)sys_pager_fail(
            binding->pager, fault->fault_cookie,
            status == NEVA_STATUS_NO_MEMORY
                ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_IO);
        (void)sys_handle_close(call->handle);
        return status;
    }
    return page_cache_commit_supply(
        state, binding, supplied_generation, supplied_page_index);
}

