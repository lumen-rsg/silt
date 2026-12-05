#include "initd_app_internal.h"

static int open_scratch_device(uint32_t* device, uint32_t* reset_generation,
                               uint32_t* catalog_generation,
                               uint16_t* catalog_count) {
    if (!device || !reset_generation || !catalog_generation
        || !catalog_count) return -1;
    NevaDeviceCatalogInfoV1 info;
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[8];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .entry_capacity = 8,
        },
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.devices, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    listing.header.expected_generation = info.generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.devices, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return -1;
    }
    int selected = -1;
    uint32_t blocks_seen = 0;
    for (uint16_t index = 0; index < listing.header.entry_count; index++) {
        if (listing.entries[index].device_class != NEVA_DEVICE_BLOCK) continue;
        if (blocks_seen++ == INITD_SCRATCH_BLOCK_INDEX) {
            selected = index;
            break;
        }
    }
    if (selected < 0) return -1;
    NevaDeviceCatalogEntryV1* entry = &listing.entries[selected];
    NevaDeviceCatalogOpenV1 open = {
        .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open),
        .expected_device_id = entry->device_id,
        .expected_generation = info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t opened = (int64_t)sys_rpc(
        g_backend.devices, DEVICE_CATALOG_RPC_OPEN,
        (uint64_t)(uintptr_t)&open, sizeof(open));
    if (opened <= 0 || opened > UINT32_MAX) return -1;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            (uint32_t)opened, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_BLOCK) {
        (void)sys_handle_close((uint32_t)opened);
        return -1;
    }
    *device = (uint32_t)opened;
    *reset_generation = device_info.reset_generation;
    *catalog_generation = info.generation;
    *catalog_count = info.device_count;
    return 0;
}

static int read_memory_state(uint64_t state[4]) {
    return sys_rpc(g_backend.system, SYSTEM_RPC_MEM_INFO,
                   (uint64_t)(uintptr_t)state, 4U * sizeof(uint64_t)) == 4
        ? 0 : -1;
}

static int arm_runtime_failure(uint32_t kind, uint32_t match) {
    return (int64_t)sys_rpc(g_backend.system, SYSTEM_RPC_VM_FAILURE_ARM,
                            kind, match) == 0 ? 0 : -1;
}

static int failure_consumed_and_memory_unchanged(const uint64_t before[4]) {
    uint64_t after[4];
    return sys_rpc(g_backend.system, SYSTEM_RPC_VM_FAILURE_STATE, 0, 0) == 0
        && read_memory_state(after) == 0
        && after[0] == before[0] && after[2] == before[2];
}

static int expect_resource_failure(uint32_t handle, uint32_t method,
                                   const void* request, size_t size,
                                   uint32_t fail_on_match) {
    uint64_t before[4];
    if (read_memory_state(before) < 0
        || arm_runtime_failure(VM_FAILURE_RESOURCE, fail_on_match) < 0) {
        return -1;
    }
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
        handle, method, (uint64_t)(uintptr_t)request, size);
    return status == NEVA_STATUS_NO_MEMORY
        && failure_consumed_and_memory_unchanged(before) ? 0 : -1;
}

static int verify_device_allocation_failures(void) {
    if (arm_runtime_failure(VM_FAILURE_RESOURCE, 1) < 0) return 1;
    uint64_t before[4];
    if (read_memory_state(before) < 0) return -1;
    uint32_t failed_device = 0;
    uint32_t failed_reset = 0;
    uint32_t failed_catalog = 0;
    uint16_t failed_count = 0;
    if (open_scratch_device(&failed_device, &failed_reset,
                            &failed_catalog, &failed_count) == 0
        || !failure_consumed_and_memory_unchanged(before)) {
        if (failed_device) (void)sys_handle_close(failed_device);
        return -1;
    }

    uint32_t device = 0;
    uint32_t reset_generation = 0;
    uint32_t catalog_generation = 0;
    uint16_t catalog_count = 0;
    if (open_scratch_device(&device, &reset_generation,
                            &catalog_generation, &catalog_count) < 0) {
        return -1;
    }
    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT,
    };
    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = 4096,
    };
    for (uint32_t match = 1; match <= 2; match++) {
        if (expect_resource_failure(device, DEVICE_RPC_OPEN_IRQ,
                                    &resource, sizeof(resource), match) < 0
            || expect_resource_failure(device, DEVICE_RPC_OPEN_MMIO,
                                       &resource, sizeof(resource), match) < 0
            || expect_resource_failure(device, DEVICE_RPC_OPEN_DMA_DOMAIN,
                                       &create, sizeof(create), match) < 0) {
            (void)sys_handle_close(device);
            return -1;
        }
    }

    int64_t mmio = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = 0x200,
        .flags = NEVA_MMIO_FLAG_READ,
    };
    for (uint32_t kind = VM_FAILURE_METADATA;
         kind <= VM_FAILURE_PAGE_TABLE; kind += 2U) {
        if (mmio <= 0 || read_memory_state(before) < 0
            || arm_runtime_failure(kind, 1) < 0
            || (NevaStatus)(int64_t)sys_rpc(
                   (uint32_t)mmio, MMIO_RPC_MAP,
                   (uint64_t)(uintptr_t)&map, sizeof(map))
                   != NEVA_STATUS_NO_MEMORY
            || !failure_consumed_and_memory_unchanged(before)) {
            if (mmio > 0) (void)sys_handle_close((uint32_t)mmio);
            (void)sys_handle_close(device);
            return -1;
        }
    }

    int64_t domain = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = 4096,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    for (uint32_t match = 1; match <= 2; match++) {
        if (domain <= 0
            || expect_resource_failure(
                   (uint32_t)domain, DMA_DOMAIN_RPC_ALLOCATE,
                   &allocate, sizeof(allocate), match) < 0) {
            if (domain > 0) (void)sys_handle_close((uint32_t)domain);
            if (mmio > 0) (void)sys_handle_close((uint32_t)mmio);
            (void)sys_handle_close(device);
            return -1;
        }
        NevaDmaDomainInfoV1 info;
        if ((NevaStatus)(int64_t)sys_rpc(
                (uint32_t)domain, DMA_DOMAIN_RPC_QUERY,
                (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK
            || info.buffer_count != 0 || info.charged_bytes != 0) {
            (void)sys_handle_close((uint32_t)domain);
            (void)sys_handle_close((uint32_t)mmio);
            (void)sys_handle_close(device);
            return -1;
        }
    }
    (void)sys_handle_close((uint32_t)domain);
    (void)sys_handle_close((uint32_t)mmio);
    (void)sys_handle_close(device);
    neva_println("B4_RESOURCE_FAILURE_MATRIX: exact rollback PASS");
    return 0;
}

int initd_verify_block_reset_restart(void) {
    int blockd = init_manifest_find_unit(&g_manifest, "blockd.service");
    int block_client = init_manifest_find_unit(
        &g_manifest, "block-client.service");
    int vfs_client = init_manifest_find_unit(&g_manifest, "vfs-client.service");
    uint64_t deadline = initd_now_ms() + 10000U;
    if (blockd < 0 || initd_wait_unit_stopped(block_client, deadline) < 0
        || initd_wait_unit_stopped(vfs_client, deadline) < 0) {
        return -1;
    }
    int failure_matrix = verify_device_allocation_failures();
    if (failure_matrix < 0) return -2;
    NevaBlockQueueStatsV1 stats;
    if (sys_service_call(
            g_backend.block_volume[0], BLOCK_VOLUME_RPC_QUEUE_STATS,
            (uint64_t)(uintptr_t)&stats, 0, 0, sizeof(stats),
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || stats.magic != NEVA_BLOCK_QUEUE_STATS_MAGIC
        || stats.active_queues != 0 || stats.inflight_requests != 0
        || stats.charged_bytes != 0 || stats.reclaimed_queues == 0) {
        return -3;
    }
    neva_println("B4_CALLER_DEATH_RECLAIM: exact charges PASS");
    // First prove plain driver death retires the old IRQ owner and permits a
    // fresh supervised domain to bind the same typed resource.
    if (initd_terminate_and_restart(blockd) < 0) return -4;

    uint32_t device = 0;
    uint32_t reset_generation = 0;
    uint32_t catalog_generation = 0;
    uint16_t catalog_count = 0;
    if (open_scratch_device(&device, &reset_generation,
                            &catalog_generation, &catalog_count) < 0) {
        return -4;
    }
    NevaDeviceResourceOpenV1 open_resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open_resource),
        .expected_reset_generation = reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_INSPECT,
    };
    int64_t irq = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&open_resource, sizeof(open_resource));
    int64_t mmio = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&open_resource, sizeof(open_resource));
    NevaDmaDomainCreateV1 create_domain = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create_domain),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = 4096,
    };
    int64_t domain = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create_domain, sizeof(create_domain));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = 4096,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer = domain > 0 ? (int64_t)sys_rpc(
        (uint32_t)domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate)) : -1;
    if (irq <= 0 || mmio <= 0 || domain <= 0 || buffer <= 0) {
        if (buffer > 0) (void)sys_handle_close((uint32_t)buffer);
        if (domain > 0) (void)sys_handle_close((uint32_t)domain);
        if (mmio > 0) (void)sys_handle_close((uint32_t)mmio);
        if (irq > 0) (void)sys_handle_close((uint32_t)irq);
        (void)sys_handle_close(device);
        return -5;
    }

    uint32_t generation = g_supervisor.units[blockd].generation;
    NevaBlockFlushV1 flush = {
        .magic = NEVA_BLOCK_FLUSH_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(flush),
        .expected_volume_generation = reset_generation,
    };
    deadline = initd_now_ms() + 10000U;
    int64_t slot = sys_service_async_call(
        g_backend.block_volume[0], BLOCK_VOLUME_RPC_FLUSH,
        (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
        deadline * 1000000ULL);
    if (slot < 0) return -6;
    // Blockd acknowledges admission before its bounded hold. Reset while the
    // operation is active so the terminal result exercises the real race.
    sys_sleep(20);
    NevaDeviceResetV1 reset = {
        .magic = NEVA_DEVICE_RESET_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(reset),
        .expected_reset_generation = reset_generation,
    };
    int64_t next_generation = (int64_t)sys_rpc(
        device, DEVICE_RPC_RESET, (uint64_t)(uintptr_t)&reset, sizeof(reset));
    NevaIrqInfoV1 irq_info;
    NevaMmioInfoV1 mmio_info;
    NevaDmaDomainInfoV1 domain_info;
    NevaDmaBufferInfoV1 buffer_info;
    int stale = next_generation > (int64_t)reset_generation
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)irq, IRQ_RPC_QUERY,
               (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
               == NEVA_STATUS_STALE
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)mmio, MMIO_RPC_QUERY,
               (uint64_t)(uintptr_t)&mmio_info, sizeof(mmio_info))
               == NEVA_STATUS_STALE
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)domain, DMA_DOMAIN_RPC_QUERY,
               (uint64_t)(uintptr_t)&domain_info, sizeof(domain_info))
               == NEVA_STATUS_STALE
        && (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)buffer, DMA_BUFFER_RPC_QUERY,
               (uint64_t)(uintptr_t)&buffer_info, sizeof(buffer_info))
               == NEVA_STATUS_STALE;
    (void)sys_handle_close((uint32_t)buffer);
    (void)sys_handle_close((uint32_t)domain);
    (void)sys_handle_close((uint32_t)mmio);
    (void)sys_handle_close((uint32_t)irq);
    (void)sys_handle_close(device);
    if (!stale) return -7;

    NevaServiceResult failed = sys_service_wait(
        (uint64_t)slot, deadline * 1000000ULL);
    if (failed.status != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)failed.value != NEVA_STATUS_PEER_RESTARTED
        || initd_wait_unit_restarted(blockd, generation, deadline) < 0) {
        return -8;
    }
    NevaBlockVolumeInfoV1 volume;
    if (sys_service_call(
            g_backend.block_volume[0], BLOCK_VOLUME_RPC_QUERY,
            (uint64_t)(uintptr_t)&volume, 0, 0, sizeof(volume),
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || volume.magic != NEVA_BLOCK_VOLUME_MAGIC
        || volume.generation != (uint32_t)next_generation) {
        return -9;
    }
    if (initd_read_namespace_path("nevfs/test.txt", "Hello from Neva!") < 0) {
        return -10;
    }

    device = 0;
    reset_generation = 0;
    if (open_scratch_device(&device, &reset_generation,
                            &catalog_generation, &catalog_count) < 0) {
        return -11;
    }
    NevaDeviceRemoveV1 remove = {
        .magic = NEVA_DEVICE_REMOVE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(remove),
        .expected_reset_generation = reset_generation,
        .expected_catalog_generation = catalog_generation,
    };
    int64_t removed_generation = (int64_t)sys_rpc(
        device, DEVICE_RPC_REMOVE, (uint64_t)(uintptr_t)&remove,
        sizeof(remove));
    NevaDeviceCatalogInfoV1 after_remove;
    NevaDeviceInfoV1 removed_info;
    int removal_valid = removed_generation > (int64_t)catalog_generation
        && (NevaStatus)(int64_t)sys_rpc(
               device, DEVICE_RPC_QUERY,
               (uint64_t)(uintptr_t)&removed_info, sizeof(removed_info))
               == NEVA_STATUS_PEER_CLOSED
        && (NevaStatus)(int64_t)sys_rpc(
               g_backend.devices, DEVICE_CATALOG_RPC_QUERY,
               (uint64_t)(uintptr_t)&after_remove, sizeof(after_remove))
               == NEVA_STATUS_OK
        && after_remove.generation == (uint32_t)removed_generation
        && after_remove.device_count + 1U == catalog_count;
    (void)sys_handle_close(device);
    if (!removal_valid) return -12;
    neva_println("B4_DEVICE_REMOVAL: catalog/resources stale PASS");
    return 0;
}

int initd_verify_filesystem_restarts(void) {
    int provider = init_manifest_find_unit(&g_manifest, "nevfsfs.service");
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    if (provider < 0 || !g_backend.activation_remote[provider]
        || sys_service_call(
               g_backend.activation_remote[provider],
               MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT,
               0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        return -1;
    }
    if (initd_terminate_and_restart(provider) < 0
        || initd_read_namespace_path("nevfs/test.txt", "Hello from Neva!") < 0
        || initd_read_namespace_path("nevfs/state.link", "A0 durable state\n") < 0
        || initd_read_namespace_path_at(
               "nevfs/state.link", USER_PAGE_SIZE, "A1") < 0) {
        return -2;
    }
    if (initd_terminate_and_restart(vfsd) < 0
        || initd_read_namespace_path("nevfs/test.txt", "Hello from Neva!") < 0
        || initd_read_namespace_path("nevfs/state.link", "A0 durable state\n") < 0
        || initd_read_namespace_path_at(
               "nevfs/state.link", USER_PAGE_SIZE, "A1") < 0) {
        return -3;
    }
    return 0;
}

int initd_verify_b7_driver_restarts(void) {
    int netd = init_manifest_find_unit(&g_manifest, "netd.service");
    int tcpip = init_manifest_find_unit(&g_manifest, "tcpip.service");
    if (netd < 0 || tcpip < 0) return -1;
    if (initd_terminate_and_restart(netd) < 0) return -2;
    // The stable driver port survives netd death, while the old shared mapping
    // is retired with its owner. Restarting tcpipd reconstructs both handles
    // and proves that no stale ring becomes ambient authority.
    if (initd_terminate_and_restart(tcpip) < 0) return -3;
    return 0;
}

int initd_verify_tty_restart(void) {
    int ttyd = init_manifest_find_unit(&g_manifest, "ttyd.service");
    if (ttyd < 0 || !g_backend.activation_remote[ttyd]) return -1;
    uint64_t deadline = initd_now_ms() + 5000U;
    int foreground = 0;
    while (!foreground && initd_now_ms() < deadline) {
        NevaServiceResult opened = sys_service_call(
            g_backend.activation_remote[ttyd], TTY_CONTROLLER_RPC_OPEN_UART,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        NevaServiceResult query = opened.handle ? sys_service_call(
            opened.handle, PTY_SLAVE_RPC_QUERY,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
        if (opened.handle) (void)sys_handle_close(opened.handle);
        foreground = query.status > 0
            && ((uint64_t)query.status & NEVA_TTY_STATE_FOREGROUND) != 0;
        if (!foreground) sys_sleep(1);
    }
    if (!foreground || initd_terminate_and_restart(ttyd) < 0) return -1;
    deadline = initd_now_ms() + 5000U;
    foreground = 0;
    while (!foreground && initd_now_ms() < deadline) {
        NevaServiceResult opened = sys_service_call(
            g_backend.activation_remote[ttyd], TTY_CONTROLLER_RPC_OPEN_UART,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        NevaServiceResult query = opened.handle ? sys_service_call(
            opened.handle, PTY_SLAVE_RPC_QUERY,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
        if (opened.handle) (void)sys_handle_close(opened.handle);
        foreground = query.status > 0
            && ((uint64_t)query.status & NEVA_TTY_STATE_FOREGROUND) != 0;
        if (!foreground) sys_sleep(1);
    }
    if (!foreground) return -1;
    neva_println("C8_TTY_RESTART: foreground authority restored PASS");
    return 0;
}

int initd_run_vm_failure_service(void) {
    if ((int64_t)sys_rpc(
            g_backend.system, SYSTEM_RPC_VM_FAILURE_STATE, 0, 0) < 0) {
        return 1;
    }
    int unit = init_manifest_find_unit(&g_manifest, "vm-failure.service");
    if (unit < 0) return -1;
    sys_sleep(100);
    if (init_supervisor_start(
            &g_supervisor, "vm-failure.service", initd_now_ms())
            != INIT_STATUS_OK
        || initd_wait_unit_stopped(unit, initd_now_ms() + 30000U) < 0
        || g_supervisor.units[unit].result != INIT_RESULT_SUCCESS) {
        return -1;
    }
    return 0;
}
