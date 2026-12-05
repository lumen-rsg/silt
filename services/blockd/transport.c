#include "blockd_internal.h"

int blockd_fail_stage(const char* stage) {
    neva_print("B4_BLOCKD: stage=");
    neva_println(stage);
    return -1;
}


static uint64_t read_features(BlockDevice* device) {
    reg_write(device, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(device, VIRTIO_MMIO_DEVICE_FEATURES);
    if (device->version == 2) {
        reg_write(device, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(device, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int setup_transport(BlockDevice* device) {
    if (reg_read(device, VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(device, VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_BLOCK) {
        return blockd_fail_stage("virtio-identity");
    }
    device->version = reg_read(device, VIRTIO_MMIO_VERSION);
    if (device->version != 1 && device->version != 2) {
        return blockd_fail_stage("virtio-version");
    }
    reg_write(device, VIRTIO_MMIO_STATUS, 0);
    memory_barrier();
    uint32_t reset_wait = 0;
    while (reset_wait < 1000000U
           && reg_read(device, VIRTIO_MMIO_STATUS) != 0) {
        if ((reset_wait & 0xFFFFU) == 0) sys_yield();
        reset_wait++;
    }
    if (reg_read(device, VIRTIO_MMIO_STATUS) != 0) {
        return blockd_fail_stage("virtio-reset");
    }
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    reg_write(device, VIRTIO_MMIO_STATUS, status);
    status |= VIRTIO_STATUS_DRIVER;
    reg_write(device, VIRTIO_MMIO_STATUS, status);
    uint64_t offered = read_features(device);
    if (device->version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        reg_write(device, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
        return blockd_fail_stage("virtio-version1-feature");
    }
    uint64_t accepted = offered & VIRTIO_BLK_F_FLUSH;
    if (device->version == 2) accepted |= VIRTIO_F_VERSION_1;
    device->flush_supported = (accepted & VIRTIO_BLK_F_FLUSH) != 0;
    reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (device->version == 2) {
        reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(device, VIRTIO_MMIO_DRIVER_FEATURES,
                  (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(device, VIRTIO_MMIO_STATUS, status);
        if ((reg_read(device, VIRTIO_MMIO_STATUS)
             & VIRTIO_STATUS_FEATURES_OK) == 0) {
            return blockd_fail_stage("virtio-features-ok");
        }
    }
    reg_write(device, VIRTIO_MMIO_QUEUE_SEL, 0);
    uint32_t maximum = reg_read(device, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (maximum < BLOCKD_QUEUE_SIZE) return blockd_fail_stage("virtio-queue-max");
    reg_write(device, VIRTIO_MMIO_QUEUE_NUM, BLOCKD_QUEUE_SIZE);
    if (device->version == 1) {
        if ((device->dma_address >> 12) > UINT32_MAX) {
            return blockd_fail_stage("virtio-legacy-address");
        }
        reg_write(device, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(device, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        reg_write(device, VIRTIO_MMIO_QUEUE_PFN,
                  (uint32_t)(device->dma_address >> 12));
    } else {
        uint64_t descriptor = device->dma_address;
        uint64_t available = device->dma_address
            + BLOCKD_QUEUE_SIZE * sizeof(VringDescriptor);
        uint64_t used = device->dma_address + BLOCKD_USED_OFFSET;
        reg_write(device, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        reg_write(device, VIRTIO_MMIO_QUEUE_DESC_HIGH,
                  (uint32_t)(descriptor >> 32));
        reg_write(device, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        reg_write(device, VIRTIO_MMIO_QUEUE_AVAIL_HIGH,
                  (uint32_t)(available >> 32));
        reg_write(device, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(device, VIRTIO_MMIO_QUEUE_USED_HIGH,
                  (uint32_t)(used >> 32));
        reg_write(device, VIRTIO_MMIO_QUEUE_READY, 1);
    }
    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(device, VIRTIO_MMIO_STATUS, status);
    memory_barrier();
    uint32_t capacity_low = reg_read(device, VIRTIO_MMIO_CONFIG);
    uint32_t capacity_high = reg_read(device, VIRTIO_MMIO_CONFIG + 4);
    device->sector_count = ((uint64_t)capacity_high << 32) | capacity_low;
    return device->sector_count ? 0 : blockd_fail_stage("virtio-capacity");
}

#if NEVA_SILT_SD
static uint32_t sd_read(void* context, uint32_t offset) {
    BlockDevice* block = context;
    uintptr_t address = (uintptr_t)block->registers + offset;
    uint32_t value;
    // The confined MMIO fault ABI accepts this exact 32-bit instruction form.
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}
static void sd_write(void* context, uint32_t offset, uint32_t value) {
    BlockDevice* block = context;
    uintptr_t address = (uintptr_t)block->registers + offset;
    __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(address) : "memory");
}
static uint64_t sd_milliseconds(void* context) {
    BlockDevice* block = context;
    return sys_rpc(block->system_handle, SYSTEM_RPC_UPTIME, 0, 0);
}
static void sd_relax(void* context) {
    (void)context;
    // A command completes in microseconds. Timer IRQs still preempt this poll;
    // a scheduler round trip for each status check needlessly delays the FIFO.
    __asm__ volatile("yield" ::: "memory");
}
static int sd_failure(BlockDevice* block, const char* stage) {
    neva_print("SILT_SD: command="); neva_print_int(block->sd.command);
    neva_print(" status="); neva_print_int(block->sd.status); neva_putc('\n');
    return blockd_fail_stage(stage);
}
static int setup_sd(BlockDevice* block) {
    block->sd = (DwSd){.context = block, .read = sd_read, .write = sd_write,
        .milliseconds = sd_milliseconds, .relax = sd_relax};
    if (dw_sd_init(&block->sd) < 0) return sd_failure(block, "sd-init");
    neva_print("SILT_SD: card sectors="); neva_print_int(block->sd.sectors); neva_putc('\n');
    uint8_t mbr[512], check[512];
    uint64_t started = sd_milliseconds(block);
    if (dw_sd_sector(&block->sd, 0, mbr, 0) < 0) return sd_failure(block, "sd-read-mbr");
    neva_print("SILT_SD: PIO sector read ms=");
    neva_print_int(sd_milliseconds(block) - started); neva_putc('\n');
    if (dw_sd_sector(&block->sd, 0, check, 0) < 0) return sd_failure(block, "sd-read-check");
    if (memcmp(mbr, check, sizeof(mbr))) return blockd_fail_stage("sd-read-unstable");
    uint32_t crc = 0xffffffffU;
    for (unsigned i = 0; i < sizeof(mbr); i++) {
        crc ^= mbr[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
    }
    neva_print("SILT_SD: sector zero CRC32(decimal)=");
    neva_print_int(~crc); neva_putc('\n');
    neva_println("SILT_SD: sector zero read; validating Silt partition map");
    if (silt_sd_partition(mbr, block->sd.sectors, &block->partition_start,
                          &block->sector_count) < 0) return blockd_fail_stage("sd-partition-map");
    block->flush_supported = 1;
    neva_print("SILT_SD: root start="); neva_print_int(block->partition_start);
    neva_print(" sectors="); neva_print_int(block->sector_count); neva_putc('\n');
    return 0;
}
#endif

int blockd_submit(BlockDevice* device, uint32_t type, uint64_t sector,
                  void* bytes) {
#if NEVA_SILT_SD
    if (device->sd.sectors) {
        if (type == VIRTIO_BLK_T_FLUSH) return dw_sd_flush(&device->sd);
        if (sector >= device->sector_count
            || (type != VIRTIO_BLK_T_IN && type != VIRTIO_BLK_T_OUT)) return -1;
        int status = dw_sd_sector(&device->sd, device->partition_start + sector,
                                  bytes, type == VIRTIO_BLK_T_OUT);
        if (status < 0) return sd_failure(device, "sd-transfer");
        return status;
    }
#endif
    if (device->ram) {
        if (type == VIRTIO_BLK_T_FLUSH) return 0;
        if (!bytes || sector >= device->sector_count) return -1;
        uint8_t* address = device->ram + sector * 512U;
        if (type == VIRTIO_BLK_T_IN) memcpy(bytes, address, 512U);
        else if (type == VIRTIO_BLK_T_OUT) memcpy(address, bytes, 512U);
        else return -1;
        return 0;
    }
    VringDescriptor* descriptors = (VringDescriptor*)device->dma;
    VringAvailable* available = (VringAvailable*)(device->dma
        + BLOCKD_QUEUE_SIZE * sizeof(VringDescriptor));
    VringUsed* used = (VringUsed*)(device->dma + BLOCKD_USED_OFFSET);
    VirtioBlockRequest* request = (VirtioBlockRequest*)(device->dma
        + BLOCKD_REQUEST_OFFSET);
    uint8_t* data = device->dma + BLOCKD_DATA_OFFSET;
    uint8_t* completion = device->dma + BLOCKD_STATUS_OFFSET;
    if (type == VIRTIO_BLK_T_OUT) {
        for (uint32_t i = 0; i < 512; i++) data[i] = ((uint8_t*)bytes)[i];
    }
    request->type = type;
    request->reserved = 0;
    request->sector = sector;
    *completion = 0xFF;
    descriptors[0] = (VringDescriptor){
        .address = device->dma_address + BLOCKD_REQUEST_OFFSET,
        .length = sizeof(*request),
        .flags = VRING_DESC_F_NEXT,
        .next = type == VIRTIO_BLK_T_FLUSH ? 2 : 1,
    };
    descriptors[1] = (VringDescriptor){
        .address = device->dma_address + BLOCKD_DATA_OFFSET,
        .length = type == VIRTIO_BLK_T_FLUSH ? 0 : 512,
        .flags = (uint16_t)(VRING_DESC_F_NEXT
            | (type == VIRTIO_BLK_T_IN ? VRING_DESC_F_WRITE : 0)),
        .next = 2,
    };
    descriptors[2] = (VringDescriptor){
        .address = device->dma_address + BLOCKD_STATUS_OFFSET,
        .length = 1,
        .flags = VRING_DESC_F_WRITE,
    };
    available->ring[device->available_index % BLOCKD_QUEUE_SIZE] = 0;
    memory_barrier();
    device->available_index++;
    available->index = device->available_index;
    memory_barrier();
    reg_write(device, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    for (uint32_t spin = 0; spin < 10000000U; spin++) {
        memory_barrier();
        if (used->index != device->used_index) {
            device->used_index = used->index;
            if (device->irq_handle) {
                // The used-ring store precedes the interrupt assertion. Do not
                // clear the device interrupt before the kernel has observed it;
                // that can collapse the level before GIC delivery.
                uint64_t uptime_ms = sys_rpc(
                    device->system_handle, SYSTEM_RPC_UPTIME, 0, 0);
                NevaStatus wait = sys_event_wait(
                    device->irq_event, (uptime_ms + 100U) * 1000000ULL, 0);
                if (wait == NEVA_STATUS_OK) {
                    device->irq_observed_count++;
                    if (!device->irq_delivery_reported) {
                        neva_println("B4_EL0_IRQ: delivered PASS");
                        device->irq_delivery_reported = 1;
                    }
                    uint32_t interrupt = reg_read(
                        device, VIRTIO_MMIO_INTERRUPT_STATUS);
                    if (interrupt) {
                        reg_write(device, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
                    }
                    NevaIrqCompleteV1 complete = {
                        .magic = NEVA_IRQ_COMPLETE_MAGIC,
                        .version = NEVA_DEVICE_ABI_VERSION,
                        .size = sizeof(complete),
                        .expected_generation = device->irq_generation,
                        .observed_count = device->irq_observed_count,
                    };
                    if ((NevaStatus)(int64_t)sys_rpc(
                            device->irq_handle, IRQ_RPC_COMPLETE,
                            (uint64_t)(uintptr_t)&complete, sizeof(complete))
                        != NEVA_STATUS_OK) {
                        return -1;
                    }
                } else {
                    neva_print("D4_BLOCK_IRQ: wait="); neva_print_int(wait);
                    neva_print(" sector="); neva_print_int(sector);
                    neva_print(" observed="); neva_print_int(device->irq_observed_count);
                    neva_print(" status="); neva_print_int(reg_read(device, VIRTIO_MMIO_INTERRUPT_STATUS));
                    neva_putc('\n');
                    return -1;
                }
            } else {
                uint32_t interrupt = reg_read(
                    device, VIRTIO_MMIO_INTERRUPT_STATUS);
                if (interrupt) {
                    reg_write(device, VIRTIO_MMIO_INTERRUPT_ACK, interrupt);
                }
            }
            if (*completion != VIRTIO_BLK_S_OK) return -1;
            if (type == VIRTIO_BLK_T_IN) {
                for (uint32_t i = 0; i < 512; i++) ((uint8_t*)bytes)[i] = data[i];
            }
            return 0;
        }
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    return -1;
}

int blockd_open_typed_device(BlockDevice* block, uint32_t block_index) {
    uint32_t catalog = blockd_startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!catalog) return blockd_fail_stage("catalog-handle");
    NevaDeviceCatalogInfoV1 catalog_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&catalog_info, sizeof(catalog_info))
            != NEVA_STATUS_OK) {
        return blockd_fail_stage("catalog-query");
    }
    struct {
        NevaDeviceCatalogListV1 header;
        NevaDeviceCatalogEntryV1 entries[8];
    } listing = {
        .header = {
            .magic = NEVA_DEVICE_CATALOG_LIST_MAGIC,
            .version = NEVA_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceCatalogListV1),
            .expected_generation = catalog_info.generation,
            .entry_capacity = 8,
        },
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return blockd_fail_stage("catalog-list");
    }
    int selected = -1;
    uint32_t blocks_seen = 0;
    for (uint16_t index = 0; index < listing.header.entry_count; index++) {
        if (listing.entries[index].device_class != NEVA_DEVICE_BLOCK) continue;
        if (blocks_seen++ == block_index) {
            selected = index;
            break;
        }
    }
    if (selected < 0) return 1;
    NevaDeviceCatalogEntryV1* entry = &listing.entries[selected];
    NevaDeviceCatalogOpenV1 open = {
        .magic = NEVA_DEVICE_CATALOG_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open),
        .expected_device_id = entry->device_id,
        .expected_generation = catalog_info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN
            | HANDLE_RIGHT_TRANSFER,
    };
    int64_t device_result = (int64_t)sys_rpc(
        catalog, DEVICE_CATALOG_RPC_OPEN, (uint64_t)(uintptr_t)&open,
        sizeof(open));
    if (device_result <= 0 || device_result > UINT32_MAX) {
        return blockd_fail_stage("device-open");
    }
    uint32_t device = (uint32_t)device_result;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            device, DEVICE_RPC_QUERY, (uint64_t)(uintptr_t)&device_info,
            sizeof(device_info)) != NEVA_STATUS_OK) {
        return blockd_fail_stage("device-query");
    }
    if (device_info.device_class != NEVA_DEVICE_BLOCK) {
        return blockd_fail_stage("device-class");
    }
    if (device_info.irq_count != 1) return blockd_fail_stage("irq-count");
    if (device_info.mmio_count != 1) return blockd_fail_stage("mmio-count");
    block->reset_generation = device_info.reset_generation;
    NevaDeviceResourceOpenV1 open_irq = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open_irq),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t irq_result = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_IRQ, (uint64_t)(uintptr_t)&open_irq,
        sizeof(open_irq));
    if (irq_result <= 0 || irq_result > UINT32_MAX) {
        return blockd_fail_stage("irq-open");
    }
    block->irq_handle = (uint32_t)irq_result;
    block->system_handle = blockd_startup_handle("system", 0);
    NevaIrqInfoV1 irq_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            block->irq_handle, IRQ_RPC_QUERY,
            (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
        != NEVA_STATUS_OK) {
        return blockd_fail_stage("irq-query");
    }
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return blockd_fail_stage("irq-event");
    block->irq_event = (uint32_t)event;
    NevaIrqBindV1 bind_irq = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind_irq),
        .event_handle = block->irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t irq_generation = (int64_t)sys_rpc(
        block->irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind_irq, sizeof(bind_irq));
    if (irq_generation <= 0 || irq_generation > UINT32_MAX) {
        neva_print("B4_BLOCKD: irq-bind status=");
        neva_print_int((uint64_t)irq_generation);
        neva_putc('\n');
        return blockd_fail_stage("irq-bind");
    }
    block->irq_generation = (uint32_t)irq_generation;
    NevaDeviceResourceOpenV1 open_mmio = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(open_mmio),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT,
    };
    int64_t mmio_result = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_MMIO, (uint64_t)(uintptr_t)&open_mmio,
        sizeof(open_mmio));
    if (mmio_result <= 0 || mmio_result > UINT32_MAX) {
        return blockd_fail_stage("mmio-open");
    }
    uint32_t mmio = (uint32_t)mmio_result;
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = NEVA_SILT_SD ? 0x204 : 0x200,
        .flags = NEVA_MMIO_FLAGS_MASK,
    };
    int64_t mapped = (int64_t)sys_rpc(
        mmio, MMIO_RPC_MAP, (uint64_t)(uintptr_t)&map, sizeof(map));
    if (mapped <= 0) return blockd_fail_stage("mmio-map");
    block->registers = (volatile uint32_t*)(uintptr_t)mapped;
#if NEVA_SILT_SD
    if (device_info.device_id != 0x524b534400000001ULL
        || device_info.dma_mode != NEVA_DMA_NONE) return blockd_fail_stage("sd-identity");
    return setup_sd(block);
#endif
    NevaDmaDomainCreateV1 create_domain = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create_domain),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 4,
        .maximum_bytes = 64U * 1024U,
    };
    int64_t domain_result = (int64_t)sys_rpc(
        device, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create_domain, sizeof(create_domain));
    if (domain_result <= 0 || domain_result > UINT32_MAX) {
        return blockd_fail_stage("dma-domain");
    }
    uint32_t domain = (uint32_t)domain_result;
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = BLOCKD_DMA_BYTES,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer_result = (int64_t)sys_rpc(
        domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate));
    if (buffer_result <= 0 || buffer_result > UINT32_MAX) {
        return blockd_fail_stage("dma-allocate");
    }
    uint32_t buffer = (uint32_t)buffer_result;
    NevaDmaBufferInfoV1 buffer_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            buffer, DMA_BUFFER_RPC_QUERY,
            (uint64_t)(uintptr_t)&buffer_info, sizeof(buffer_info))
            != NEVA_STATUS_OK) {
        return blockd_fail_stage("dma-query");
    }
    int64_t dma_mapping = (int64_t)sys_rpc(
        buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (dma_mapping <= 0) return blockd_fail_stage("dma-map");
    block->dma = (uint8_t*)(uintptr_t)dma_mapping;
    block->dma_address = buffer_info.device_address;
    return setup_transport(block);
}

int blockd_self_test(BlockDevice* device) {
    uint8_t original[512];
    uint8_t pattern[512];
    uint8_t observed[512];
    uint64_t sector = device->sector_count - 1U;
    for (uint32_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t)(i ^ 0xB4U);
        observed[i] = 0;
    }
    if (blockd_submit(device, VIRTIO_BLK_T_IN, sector, original) < 0
        || blockd_submit(device, VIRTIO_BLK_T_OUT, sector, pattern) < 0
        || (device->flush_supported
            && blockd_submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) < 0)
        || blockd_submit(device, VIRTIO_BLK_T_IN, sector, observed) < 0) {
        return blockd_fail_stage("io-blockd_submit");
    }
    int equal = 1;
    for (uint32_t i = 0; i < sizeof(pattern); i++) {
        if (pattern[i] != observed[i]) equal = 0;
    }
    int restore = blockd_submit(device, VIRTIO_BLK_T_OUT, sector, original);
    if (device->flush_supported
        && blockd_submit(device, VIRTIO_BLK_T_FLUSH, 0, NULL) < 0) {
        restore = -1;
    }
    return equal && restore == 0 && device->flush_supported
        ? 0 : blockd_fail_stage("io-verify-restore");
}

