#pragma once

#include "libneva.h"

#include "device_abi.h"
#include "device_service.h"

#define INITD_CONTROL_READY 1U

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_NETWORK 1U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_NET_F_MAC (1ULL << 5)
#define VIRTIO_NET_F_STATUS (1ULL << 16)

#define VIRTIO_MMIO_MAGIC_VALUE 0x000U
#define VIRTIO_MMIO_VERSION 0x004U
#define VIRTIO_MMIO_DEVICE_ID 0x008U
#define VIRTIO_MMIO_DEVICE_FEATURES 0x010U
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014U
#define VIRTIO_MMIO_DRIVER_FEATURES 0x020U
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024U
#define VIRTIO_MMIO_GUEST_PAGE_SIZE 0x028U
#define VIRTIO_MMIO_QUEUE_SEL 0x030U
#define VIRTIO_MMIO_QUEUE_NUM_MAX 0x034U
#define VIRTIO_MMIO_QUEUE_NUM 0x038U
#define VIRTIO_MMIO_QUEUE_ALIGN 0x03CU
#define VIRTIO_MMIO_QUEUE_PFN 0x040U
#define VIRTIO_MMIO_QUEUE_READY 0x044U
#define VIRTIO_MMIO_QUEUE_NOTIFY 0x050U
#define VIRTIO_MMIO_INTERRUPT_STATUS 0x060U
#define VIRTIO_MMIO_INTERRUPT_ACK 0x064U
#define VIRTIO_MMIO_STATUS 0x070U
#define VIRTIO_MMIO_QUEUE_DESC_LOW 0x080U
#define VIRTIO_MMIO_QUEUE_DESC_HIGH 0x084U
#define VIRTIO_MMIO_QUEUE_AVAIL_LOW 0x090U
#define VIRTIO_MMIO_QUEUE_AVAIL_HIGH 0x094U
#define VIRTIO_MMIO_QUEUE_USED_LOW 0x0A0U
#define VIRTIO_MMIO_QUEUE_USED_HIGH 0x0A4U
#define VIRTIO_MMIO_CONFIG 0x100U

#define VRING_DESC_F_NEXT 1U
#define VRING_DESC_F_WRITE 2U
#define NETD_QUEUE_SIZE 16U
#define NETD_DMA_BYTES 65536U
#define NETD_RX_DESC_OFFSET 0U
#define NETD_RX_AVAIL_OFFSET 256U
#define NETD_RX_USED_OFFSET 4096U
#define NETD_RX_DATA_OFFSET 8192U
#define NETD_RX_SLOT_BYTES 1536U
#define NETD_TX_DESC_OFFSET 32768U
#define NETD_TX_AVAIL_OFFSET 33024U
#define NETD_TX_USED_OFFSET 36864U
#define NETD_TX_DATA_OFFSET 40960U
#define NETD_VIRTIO_HEADER_BYTES 10U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[NETD_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[NETD_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    volatile uint32_t* registers;
    uint8_t* dma;
    uint64_t dma_address;
    uint32_t device_handle;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t version;
    uint16_t rx_used;
    uint16_t tx_available;
    uint16_t tx_used;
    uint64_t irq_count;
    uint8_t mac[6];
    uint8_t link_up;
} NetDevice;

typedef struct {
    uint8_t active;
    uint32_t owner_pid;
    uint32_t ring_handle;
    uint32_t event_handle;
    uint32_t generation;
    NevaPacketRingHeaderV1* ring;
} NetClient;

extern NetDevice g_device;
extern NetClient g_client;
extern uint64_t g_tx_packets;
extern uint64_t g_rx_packets;
extern uint64_t g_rejected_packets;
extern uint32_t g_ring_generation;

static inline uint32_t virtio_net_header_bytes(void) {
    return g_device.version == 2U ? 12U : NETD_VIRTIO_HEADER_BYTES;
}

static inline void memory_barrier(void) {
    neva_memory_barrier();
}

static inline uint32_t reg_read(uint32_t offset) {
    return g_device.registers[offset / sizeof(uint32_t)];
}

static inline void reg_write(uint32_t offset, uint32_t value) {
    g_device.registers[offset / sizeof(uint32_t)] = value;
}

// main.c
uint32_t netd_startup_handle(const char* name, uint32_t type);
int netd_fail(const char* stage);

// virtio.c
int netd_open_network_device(void);
int netd_setup_device(void);

// ring.c
NevaStatus netd_process_tx(void);
void netd_service_irq(void);
void netd_process_rx(void);
void netd_close_client(void);
NevaStatus netd_open_ring(const NevaServiceInvocation* call);
