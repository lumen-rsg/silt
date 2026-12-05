#pragma once

#include "libneva.h"

#include "device_abi.h"
#include "block_service.h"
#if NEVA_SILT_SD
#include "dw_sd.h"
#endif

#define INITD_CONTROL_READY 1U
#define BLOCKD_DEVICE_COUNT 4U
#define BLOCKD_SCRATCH_DEVICE_INDEX 3U
#define BLOCKD_FAT_DEVICE_INDEX 2U
#define BLOCKD_EXT4_DEVICE_INDEX 1U
#define BLOCKD_NEVFS_DEVICE_INDEX 0U

#define VIRTIO_MAGIC 0x74726976U
#define VIRTIO_DEVICE_BLOCK 2U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_BLK_F_FLUSH (1ULL << 9)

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
#define BLOCKD_QUEUE_SIZE 8U
#define BLOCKD_DMA_BYTES 16384U
#define BLOCKD_USED_OFFSET 4096U
#define BLOCKD_REQUEST_OFFSET 8192U
#define BLOCKD_DATA_OFFSET (BLOCKD_REQUEST_OFFSET + 16U)
#define BLOCKD_STATUS_OFFSET (BLOCKD_DATA_OFFSET + 512U)
#define VIRTIO_BLK_T_IN 0U
#define VIRTIO_BLK_T_OUT 1U
#define VIRTIO_BLK_T_FLUSH 4U
#define VIRTIO_BLK_S_OK 0U
#define BLOCKD_VOLUME_ID 1ULL
#define BLOCKD_FAT_VOLUME_ID 2ULL
#define BLOCKD_EXT4_VOLUME_ID 3ULL
#define BLOCKD_NEVFS_VOLUME_ID 4ULL
#define BLOCKD_CLIENT_QUEUE_MAX 4U
#define BLOCKD_CLIENT_DATA_BYTES 4096U
#define BLOCKD_CLIENT_SECTORS_MAX 8U

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} VringDescriptor;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[BLOCKD_QUEUE_SIZE];
    uint16_t used_event;
} VringAvailable;

typedef struct {
    uint32_t id;
    uint32_t length;
} VringUsedElement;

typedef struct {
    uint16_t flags;
    uint16_t index;
    VringUsedElement ring[BLOCKD_QUEUE_SIZE];
    uint16_t available_event;
} VringUsed;

typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} VirtioBlockRequest;

_Static_assert(sizeof(VringDescriptor) == 16, "virtio descriptor layout");
_Static_assert(sizeof(VirtioBlockRequest) == 16, "virtio request layout");

typedef struct {
#if NEVA_SILT_SD
    DwSd sd;
    uint64_t partition_start;
#endif
    uint8_t* ram;
    volatile uint32_t* registers;
    uint8_t* dma;
    uint64_t dma_address;
    uint64_t sector_count;
    uint16_t available_index;
    uint16_t used_index;
    uint32_t version;
    uint32_t irq_handle;
    uint32_t irq_event;
    uint32_t irq_generation;
    uint32_t reset_generation;
    uint32_t system_handle;
    uint64_t irq_observed_count;
    uint8_t flush_supported;
    uint8_t irq_delivery_reported;
} BlockDevice;

typedef struct {
    uint8_t active;
    uint32_t ring_handle;
    uint32_t data_handle;
    uint32_t generation;
    uint32_t volume_generation;
    uint32_t flags;
    uint32_t queue_depth;
    uint32_t maximum_request_sectors;
    uint64_t object_id;
    uint64_t volume_id;
    uint32_t device_index;
    uint32_t owner_pid;
    uint64_t start_sector;
    uint64_t sector_count;
    NevaBlockRingHeaderV1* ring;
    uint8_t* data;
} BlockClientQueue;

typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t reserved;
} BlockdProcessInfo;

typedef struct {
    uint64_t id;
    BlockDevice* device;
    uint32_t device_index;
    uint64_t start_sector;
    uint64_t sector_count;
} BlockVolumeSpec;

extern BlockClientQueue g_client_queues[BLOCKD_CLIENT_QUEUE_MAX];
extern uint64_t g_next_queue_id;
extern uint64_t g_reclaimed_queues;
extern uint32_t g_scratch_flush_calls;

static inline uint32_t reg_read(BlockDevice* device, uint32_t offset) {
    return device->registers[offset / sizeof(uint32_t)];
}

static inline void reg_write(BlockDevice* device, uint32_t offset,
                             uint32_t value) {
    device->registers[offset / sizeof(uint32_t)] = value;
}

static inline void memory_barrier(void) {
    __asm__ volatile("dmb ish" ::: "memory");
}

// main.c
uint32_t blockd_startup_handle(const char* name, uint32_t type);

// transport.c
int blockd_fail_stage(const char* stage);
int blockd_submit(BlockDevice* device, uint32_t type, uint64_t sector,
                  void* buffer);
int blockd_open_typed_device(BlockDevice* block, uint32_t block_index);
int blockd_self_test(BlockDevice* device);

// client_queue.c
void blockd_close_client_queue(BlockClientQueue* queue);
void blockd_reclaim_dead_callers(uint32_t system);
BlockClientQueue* blockd_find_client_queue(uint64_t object_id);
NevaStatus blockd_kick_client_queue(BlockDevice* device,
                                    BlockClientQueue* queue);
NevaStatus blockd_serve_volume_open_queue(
    BlockDevice devices[BLOCKD_DEVICE_COUNT], uint32_t port,
    const NevaServiceInvocation* call, uint32_t* reply_handle);

// rpc.c
int blockd_volume_spec(BlockDevice devices[BLOCKD_DEVICE_COUNT],
                       uint64_t volume_id, BlockVolumeSpec* output);
NevaStatus blockd_serve_block_call(BlockDevice devices[BLOCKD_DEVICE_COUNT],
                                   uint32_t port,
                                   const NevaServiceInvocation* call,
                                   uint32_t* reply_handle);
