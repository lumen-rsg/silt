#include "netd_internal.h"

NetDevice g_device;
NetClient g_client;
uint64_t g_tx_packets;
uint64_t g_rx_packets;
uint64_t g_rejected_packets;
uint32_t g_ring_generation;

uint32_t netd_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int notify_ready(void) {
    uint32_t control = netd_startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}

int netd_fail(const char* stage) {
    neva_print("B7_NETD: stage=");
    neva_println(stage);
    return -1;
}

static NevaStatus serve_call(const NevaServiceInvocation* call) {
    if (!call || call->object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || call->interface_id != NEVA_NET_DRIVER_INTERFACE_ID) {
        return NEVA_STATUS_BAD_HANDLE;
    }
    if (call->method == NET_DRIVER_RPC_QUERY
        && call->payload_length == sizeof(NevaNetDriverInfoV1)) {
        NevaNetDriverInfoV1* info =
            (NevaNetDriverInfoV1*)(uintptr_t)call->arg0;
        *info = (NevaNetDriverInfoV1){
            .magic = NEVA_NET_DRIVER_INFO_MAGIC,
            .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
            .size = sizeof(*info),
            .generation = g_client.generation,
            .reset_generation = g_device.reset_generation,
            .flags = NEVA_PACKET_FLAGS_MASK,
            .maximum_packet_bytes = NEVA_PACKET_BYTES_MAX,
            .link_up = g_device.link_up,
            .tx_packets = g_tx_packets,
            .rx_packets = g_rx_packets,
            .rejected_packets = g_rejected_packets,
        };
        memcpy(info->mac, g_device.mac, sizeof(info->mac));
        return NEVA_STATUS_OK;
    }
    if (call->method == NET_DRIVER_RPC_OPEN_RING) return netd_open_ring(call);
    if (call->method == NET_DRIVER_RPC_KICK && call->payload_length == 0) {
        NevaStatus status = netd_process_tx();
        netd_process_rx();
        return status;
    }
    if (call->method == NET_DRIVER_RPC_CLOSE && call->payload_length == 0) {
        netd_close_client();
        return NEVA_STATUS_OK;
    }
    return NEVA_STATUS_NOT_SUPPORTED;
}

void main(void) {
    int opened = netd_open_network_device();
    if (opened > 0) {
        neva_println("B7_NETD: headless ready");
        uint32_t headless_binding = neva_activation_bind();
        if (!headless_binding || !notify_ready()) sys_exit(1);
        while (1) {
            NevaServiceInvocation call = sys_service_recv(
                headless_binding, NEVA_DEADLINE_INFINITE);
            if (call.status != NEVA_STATUS_OK) sys_exit(1);
            (void)sys_service_reply(
                headless_binding, call.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
        }
    }
    if (opened < 0 || netd_setup_device() < 0) sys_exit(1);
    uint32_t binding = neva_activation_bind();
    if (!binding || !notify_ready()) sys_exit(1);
    neva_println("B7_EL0_NET_DRIVER: ready PASS");
    while (1) {
        netd_service_irq();
        netd_process_rx();
        uint64_t now = sys_rpc(
            netd_startup_handle("system", 0), SYSTEM_RPC_UPTIME, 0, 0);
        NevaServiceInvocation call = sys_service_recv(
            binding, (now + 1U) * 1000000ULL);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_TIMED_OUT) {
            continue;
        }
        if (call.status != NEVA_STATUS_OK) sys_exit(1);
        NevaStatus status = serve_call(&call);
        if (sys_service_reply(binding, call.invocation,
                              (uint64_t)(int64_t)status, 0)
            != NEVA_STATUS_OK) {
            sys_exit(1);
        }
    }
}
