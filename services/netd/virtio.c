#include "netd_internal.h"

int netd_open_network_device(void) {
    uint32_t catalog = netd_startup_handle(
        "devices", NEVA_OBJECT_TYPE_DEVICE_CATALOG);
    if (!catalog) return netd_fail("catalog");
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
            catalog, DEVICE_CATALOG_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return netd_fail("catalog-query");
    }
    listing.header.expected_generation = info.generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            catalog, DEVICE_CATALOG_RPC_LIST,
            (uint64_t)(uintptr_t)&listing, sizeof(listing)) != NEVA_STATUS_OK) {
        return netd_fail("catalog-list");
    }
    int selected = -1;
    for (uint16_t i = 0; i < listing.header.entry_count; i++) {
        if (listing.entries[i].device_class == NEVA_DEVICE_NETWORK) {
            selected = i;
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
        .expected_generation = info.generation,
        .entry_index = (uint16_t)selected,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t device = (int64_t)sys_rpc(
        catalog, DEVICE_CATALOG_RPC_OPEN,
        (uint64_t)(uintptr_t)&open, sizeof(open));
    if (device <= 0 || device > UINT32_MAX) return netd_fail("device-open");
    g_device.device_handle = (uint32_t)device;
    NevaDeviceInfoV1 device_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_device.device_handle, DEVICE_RPC_QUERY,
            (uint64_t)(uintptr_t)&device_info, sizeof(device_info))
            != NEVA_STATUS_OK
        || device_info.device_class != NEVA_DEVICE_NETWORK
        || device_info.irq_count != 1 || device_info.mmio_count != 1) {
        return netd_fail("device-query");
    }
    g_device.reset_generation = device_info.reset_generation;

    NevaDeviceResourceOpenV1 resource = {
        .magic = NEVA_DEVICE_RESOURCE_OPEN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(resource),
        .expected_reset_generation = device_info.reset_generation,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN,
    };
    int64_t irq = (int64_t)sys_rpc(
        g_device.device_handle, DEVICE_RPC_OPEN_IRQ,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    if (irq <= 0 || irq > UINT32_MAX) return netd_fail("irq-open");
    g_device.irq_handle = (uint32_t)irq;
    NevaIrqInfoV1 irq_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_device.irq_handle, IRQ_RPC_QUERY,
            (uint64_t)(uintptr_t)&irq_info, sizeof(irq_info))
            != NEVA_STATUS_OK) {
        return netd_fail("irq-query");
    }
    int64_t event = sys_event_create(0, 1);
    if (event <= 0 || event > UINT32_MAX) return netd_fail("irq-event");
    g_device.irq_event = (uint32_t)event;
    NevaIrqBindV1 bind = {
        .magic = NEVA_IRQ_BIND_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(bind),
        .event_handle = g_device.irq_event,
        .expected_generation = irq_info.generation,
        .flags = NEVA_IRQ_FLAG_MASK_ON_DELIVERY,
    };
    int64_t generation = (int64_t)sys_rpc(
        g_device.irq_handle, IRQ_RPC_BIND_EVENT,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (generation <= 0 || generation > UINT32_MAX) return netd_fail("irq-bind");
    g_device.irq_generation = (uint32_t)generation;

    resource.requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
        | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT;
    int64_t mmio = (int64_t)sys_rpc(
        g_device.device_handle, DEVICE_RPC_OPEN_MMIO,
        (uint64_t)(uintptr_t)&resource, sizeof(resource));
    NevaMmioMapV1 map = {
        .magic = NEVA_MMIO_MAP_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(map),
        .length = 0x200,
        .flags = NEVA_MMIO_FLAGS_MASK,
    };
    int64_t mapped = mmio > 0 ? (int64_t)sys_rpc(
        (uint32_t)mmio, MMIO_RPC_MAP,
        (uint64_t)(uintptr_t)&map, sizeof(map)) : -1;
    if (mapped <= 0) return netd_fail("mmio-map");
    g_device.registers = (volatile uint32_t*)(uintptr_t)mapped;

    NevaDmaDomainCreateV1 create = {
        .magic = NEVA_DMA_DOMAIN_CREATE_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(create),
        .mode_ceiling = NEVA_DMA_BOUNCE,
        .maximum_buffers = 1,
        .maximum_bytes = NETD_DMA_BYTES,
    };
    int64_t domain = (int64_t)sys_rpc(
        g_device.device_handle, DEVICE_RPC_OPEN_DMA_DOMAIN,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    NevaDmaAllocateV1 allocate = {
        .magic = NEVA_DMA_ALLOC_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(allocate),
        .byte_length = NETD_DMA_BYTES,
        .alignment = 4096,
        .flags = NEVA_DMA_FLAGS_MASK,
    };
    int64_t buffer = domain > 0 ? (int64_t)sys_rpc(
        (uint32_t)domain, DMA_DOMAIN_RPC_ALLOCATE,
        (uint64_t)(uintptr_t)&allocate, sizeof(allocate)) : -1;
    NevaDmaBufferInfoV1 buffer_info;
    if (buffer <= 0 || buffer > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               (uint32_t)buffer, DMA_BUFFER_RPC_QUERY,
               (uint64_t)(uintptr_t)&buffer_info, sizeof(buffer_info))
               != NEVA_STATUS_OK) {
        return netd_fail("dma-allocate");
    }
    int64_t dma = (int64_t)sys_rpc(
        (uint32_t)buffer, DMA_BUFFER_RPC_MAP_CPU, 0, 0);
    if (dma <= 0) return netd_fail("dma-map");
    g_device.dma = (uint8_t*)(uintptr_t)dma;
    g_device.dma_address = buffer_info.device_address;
    return 0;
}

static uint64_t read_features(void) {
    reg_write(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = reg_read(VIRTIO_MMIO_DEVICE_FEATURES);
    if (g_device.version == 2) {
        reg_write(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)reg_read(VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

static int setup_queue(uint32_t queue, uint32_t descriptor_offset,
                       uint32_t available_offset, uint32_t used_offset) {
    reg_write(VIRTIO_MMIO_QUEUE_SEL, queue);
    if (reg_read(VIRTIO_MMIO_QUEUE_NUM_MAX) < NETD_QUEUE_SIZE) return -1;
    reg_write(VIRTIO_MMIO_QUEUE_NUM, NETD_QUEUE_SIZE);
    uint64_t descriptor = g_device.dma_address + descriptor_offset;
    uint64_t available = g_device.dma_address + available_offset;
    uint64_t used = g_device.dma_address + used_offset;
    if (g_device.version == 1) {
        if ((descriptor & 4095U) != 0 || (descriptor >> 12) > UINT32_MAX) {
            return -1;
        }
        reg_write(VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        reg_write(VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        reg_write(VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(descriptor >> 12));
    } else {
        reg_write(VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)descriptor);
        reg_write(VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(descriptor >> 32));
        reg_write(VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)available);
        reg_write(VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(available >> 32));
        reg_write(VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
        reg_write(VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
        reg_write(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    return 0;
}

int netd_setup_device(void) {
    if (reg_read(VIRTIO_MMIO_MAGIC_VALUE) != VIRTIO_MAGIC
        || reg_read(VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEVICE_NETWORK) {
        return netd_fail("virtio-identity");
    }
    g_device.version = reg_read(VIRTIO_MMIO_VERSION);
    if (g_device.version != 1 && g_device.version != 2) {
        return netd_fail("virtio-version");
    }
    reg_write(VIRTIO_MMIO_STATUS, 0);
    memory_barrier();
    for (uint32_t spin = 0; spin < 1000000U
                            && reg_read(VIRTIO_MMIO_STATUS) != 0; spin++) {
        if ((spin & 0xFFFFU) == 0) sys_yield();
    }
    if (reg_read(VIRTIO_MMIO_STATUS) != 0) return netd_fail("virtio-reset");
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    reg_write(VIRTIO_MMIO_STATUS, status);
    uint64_t offered = read_features();
    if (g_device.version == 2 && (offered & VIRTIO_F_VERSION_1) == 0) {
        return netd_fail("virtio-modern");
    }
    uint64_t accepted = offered & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    if (g_device.version == 2) accepted |= VIRTIO_F_VERSION_1;
    reg_write(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    reg_write(VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (g_device.version == 2) {
        reg_write(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        reg_write(VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
        status |= VIRTIO_STATUS_FEATURES_OK;
        reg_write(VIRTIO_MMIO_STATUS, status);
        if ((reg_read(VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
            reg_write(VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_FAILED);
            return netd_fail("virtio-features");
        }
    }
    if (setup_queue(0, NETD_RX_DESC_OFFSET, NETD_RX_AVAIL_OFFSET,
                    NETD_RX_USED_OFFSET) < 0
        || setup_queue(1, NETD_TX_DESC_OFFSET, NETD_TX_AVAIL_OFFSET,
                       NETD_TX_USED_OFFSET) < 0) {
        return netd_fail("virtio-queues");
    }
    VringDescriptor* descriptors = (VringDescriptor*)(
        g_device.dma + NETD_RX_DESC_OFFSET);
    VringAvailable* available = (VringAvailable*)(
        g_device.dma + NETD_RX_AVAIL_OFFSET);
    for (uint32_t i = 0; i < NETD_QUEUE_SIZE; i++) {
        descriptors[i] = (VringDescriptor){
            .address = g_device.dma_address + NETD_RX_DATA_OFFSET
                + i * NETD_RX_SLOT_BYTES,
            .length = NETD_RX_SLOT_BYTES,
            .flags = VRING_DESC_F_WRITE,
        };
        available->ring[i] = (uint16_t)i;
    }
    available->index = NETD_QUEUE_SIZE;
    memory_barrier();
    status |= VIRTIO_STATUS_DRIVER_OK;
    reg_write(VIRTIO_MMIO_STATUS, status);
    reg_write(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    uint32_t mac_low = reg_read(VIRTIO_MMIO_CONFIG);
    uint32_t mac_high = reg_read(VIRTIO_MMIO_CONFIG + 4);
    g_device.mac[0] = (uint8_t)mac_low;
    g_device.mac[1] = (uint8_t)(mac_low >> 8);
    g_device.mac[2] = (uint8_t)(mac_low >> 16);
    g_device.mac[3] = (uint8_t)(mac_low >> 24);
    g_device.mac[4] = (uint8_t)mac_high;
    g_device.mac[5] = (uint8_t)(mac_high >> 8);
    g_device.link_up = (accepted & VIRTIO_NET_F_STATUS) != 0
        ? (uint8_t)((mac_high >> 16) & 1U) : 1U;
    return 0;
}
