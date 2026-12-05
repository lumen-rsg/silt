#include "blockd_internal.h"

BlockClientQueue g_client_queues[BLOCKD_CLIENT_QUEUE_MAX];
uint64_t g_next_queue_id = 16;
uint64_t g_reclaimed_queues;
uint32_t g_scratch_flush_calls;

uint32_t blockd_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int notify_ready(void) {
    uint32_t control = blockd_startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}


void main(void) {
    static BlockDevice devices[BLOCKD_DEVICE_COUNT];
    if (NEVA_SILT_RAM) {
#if NEVA_SILT_RAM
        extern uint8_t silt_ram_start[], silt_ram_end[];
        devices[0].ram = silt_ram_start;
        devices[0].sector_count = (size_t)(silt_ram_end - silt_ram_start) / 512U;
        devices[0].flush_supported = 1;
        devices[0].reset_generation = 1;
        devices[0].system_handle = blockd_startup_handle("system", 0);
        if (!devices[0].sector_count || !devices[0].system_handle) sys_exit(1);
        neva_println("SILT_RAM_BLOCK: private volatile NevFS seed ready");
#endif
    } else if (NEVA_SILT_SD) {
        if (blockd_open_typed_device(&devices[0], 0) != 0) sys_exit(1);
        neva_println("SILT_SD_BLOCK: persistent NevFS partition ready");
    } else {
        for (uint32_t index = 0; index < BLOCKD_DEVICE_COUNT; index++) {
            int opened = blockd_open_typed_device(&devices[index], index);
            if (opened != 0) {
                neva_println(opened > 0
                    ? "B4_BLOCKD: waiting for complete device set"
                    : "B4_EL0_BLOCKD: FAIL");
                sys_exit(opened > 0 ? 0 : 1);
            }
        }
        if (blockd_self_test(&devices[BLOCKD_SCRATCH_DEVICE_INDEX]) < 0) {
            neva_println("B4_EL0_BLOCKD: FAIL");
            sys_exit(1);
        }
        neva_println("B4_EL0_BLOCKD: read/write/flush PASS");
    }
    uint32_t activation = blockd_startup_handle(
        "activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    if (!activation) {
        (void)blockd_fail_stage("activation-handle");
        sys_exit(1);
    }
    uint32_t binding = neva_activation_bind();
    if (!binding) {
        (void)blockd_fail_stage("activation-bind");
        sys_exit(1);
    }
    if (!notify_ready()) {
        (void)blockd_fail_stage("notify-ready");
        sys_exit(1);
    }
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        uint32_t reply_handle = NEVA_INVALID_HANDLE;
        NevaStatus status = blockd_serve_block_call(
            devices, activation, &call, &reply_handle);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, reply_handle)
            != NEVA_STATUS_OK) {
            if (reply_handle) (void)sys_handle_close(reply_handle);
        }
    }
}
