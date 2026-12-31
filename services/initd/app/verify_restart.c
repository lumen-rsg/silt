#include "initd_app_internal.h"

uint64_t initd_now_ms(void) {
    return sys_rpc(g_backend.system, SYSTEM_RPC_UPTIME, 0, 0);
}

void initd_poll_runtime(uint64_t current) {
    initd_capability_poll_controls(&g_backend, &g_supervisor, current);
    initd_capability_poll_processes(&g_backend, &g_supervisor, current);
    (void)init_supervisor_step(&g_supervisor, current);
}

int initd_wait_unit_stopped(int unit, uint64_t deadline_ms) {
    if (unit < 0) return -1;
    while (g_backend.process[unit]) {
        uint64_t current = initd_now_ms();
        initd_poll_runtime(current);
        if (!g_backend.process[unit] || current >= deadline_ms) break;
        initd_capability_wait_until(&g_backend, &g_supervisor, deadline_ms, 50U);
    }
    return g_backend.process[unit] ? -1 : 0;
}

int initd_wait_unit_restarted(int unit, uint32_t generation,
                              uint64_t deadline_ms) {
    if (unit < 0) return -1;
    while (1) {
        uint64_t current = initd_now_ms();
        initd_poll_runtime(current);
        if (g_backend.process[unit]
            && g_supervisor.units[unit].state == INIT_STATE_READY
            && g_supervisor.units[unit].generation > generation) {
            return 0;
        }
        if (current >= deadline_ms) break;
        initd_capability_wait_until(&g_backend, &g_supervisor, deadline_ms, 50U);
    }
    NevaProcessInfoV1 info = { 0 };
    NevaStatus query = g_backend.process[unit]
        ? (NevaStatus)(int64_t)sys_rpc(
              g_backend.process[unit], PROCESS_RPC_QUERY,
              (uint64_t)(uintptr_t)&info, sizeof(info))
        : NEVA_STATUS_BAD_HANDLE;
    neva_print("INITD_RESTART_DIAG: unit=");
    neva_print_int((uint64_t)unit);
    neva_print(" process=");
    neva_print_int(g_backend.process[unit]);
    neva_print(" query=");
    neva_print_int((uint64_t)(int64_t)query);
    neva_print(" process_state=");
    neva_print_int(query == NEVA_STATUS_OK ? info.state : UINT32_MAX);
    neva_print(" supervisor_state=");
    neva_print_int(g_supervisor.units[unit].state);
    neva_print(" generation=");
    neva_print_int(g_supervisor.units[unit].generation);
    neva_print(" expected_after=");
    neva_print_int(generation);
    neva_putc('\n');
    return -1;
}

int initd_terminate_and_restart(int unit) {
    if (unit < 0 || !g_backend.process[unit]) return -1;
    uint32_t generation = g_supervisor.units[unit].generation;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.process[unit], PROCESS_RPC_TERMINATE,
            INIT_RESULT_SIGNAL, 0) != NEVA_STATUS_OK) {
        return -1;
    }
    return initd_wait_unit_restarted(unit, generation,
                                     initd_now_ms() + 10000U);
}

int initd_verify_bundle_object(void) {
    NevaBootBundleInfoV1 info;
    int64_t status = (int64_t)sys_rpc(
        g_backend.bundle, BOOT_BUNDLE_RPC_VERIFY,
        (uint64_t)(uintptr_t)&info, sizeof(info));
    if (status != NEVA_STATUS_OK || info.magic != NEVA_BOOT_INFO_MAGIC
        || info.version != NEVA_SERVICE_ABI_VERSION || info.size != sizeof(info)
        || info.flags != 0 || info.artifact_count == 0
        || info.artifact_count > NEVA_BOOT_ARTIFACT_MAX || info.bundle_id == 0
        || info.rollback_index != 0) {
        return -1;
    }
#if !NEVA_SILT_MINIMAL
    NevaBootArtifactV1 artifacts[NEVA_BOOT_ARTIFACT_MAX];
    status = (int64_t)sys_rpc(
        g_backend.bundle, BOOT_BUNDLE_RPC_LIST,
        (uint64_t)(uintptr_t)artifacts, NEVA_BOOT_ARTIFACT_MAX);
    return status == (int64_t)info.artifact_count ? 0 : -1;
#else
    return 0;
#endif
}

int initd_verify_activation_restart(void) {
    int unit = init_manifest_find_unit(&g_manifest, "tcpip.service");
    if (unit < 0 || !g_backend.process[unit]
        || !g_backend.activation_remote[unit]) {
        return -1;
    }
    NevaRemoteObjectInfoV1 before;
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.activation_remote[unit], REMOTE_OBJECT_RPC_QUERY,
            (uint64_t)(uintptr_t)&before, sizeof(before)) != NEVA_STATUS_OK) {
        return -2;
    }
    if ((NevaStatus)(int64_t)sys_rpc(
            g_backend.process[unit], PROCESS_RPC_TERMINATE,
            INIT_RESULT_SIGNAL, 0) != NEVA_STATUS_OK) {
        return -3;
    }

    uint64_t deadline_ms = initd_now_ms() + 5000U;
    while (g_backend.process[unit]) {
        uint64_t current = initd_now_ms();
        initd_poll_runtime(current);
        if (!g_backend.process[unit] || current >= deadline_ms) break;
        initd_capability_wait_until(&g_backend, &g_supervisor, deadline_ms, 50U);
    }
    if (g_backend.process[unit]) return -4;

    int64_t slot = sys_service_async_call(
        g_backend.activation_remote[unit], SERVICE_ACTIVATION_RPC_RESOLVE,
        0, 0, 0, 0, deadline_ms * 1000000ULL);
    if (slot < 0) return -5;

    while (1) {
        uint64_t current = initd_now_ms();
        initd_poll_runtime(current);
        if (g_supervisor.units[unit].state == INIT_STATE_READY
            && g_supervisor.units[unit].generation > 1U) {
            break;
        }
        if (current >= deadline_ms) break;
        initd_capability_wait_until(&g_backend, &g_supervisor, deadline_ms, 50U);
    }
    if (g_supervisor.units[unit].state != INIT_STATE_READY) return -6;

    NevaServiceResult resolved = sys_service_wait(
        (uint64_t)slot, deadline_ms * 1000000ULL);
    NevaRemoteObjectInfoV1 after;
    NevaStatus query_status = (NevaStatus)(int64_t)sys_rpc(
        g_backend.activation_remote[unit], REMOTE_OBJECT_RPC_QUERY,
        (uint64_t)(uintptr_t)&after, sizeof(after));
    int valid = resolved.status == NEVA_STATUS_OK && resolved.handle != 0
        && query_status == NEVA_STATUS_OK
        && after.generation > before.generation;
    if (!valid) {
        neva_print("ACTIVATION_DIAG: result=");
        neva_print_int((uint64_t)(int64_t)resolved.status);
        neva_print(" handle=");
        neva_print_int(resolved.handle);
        neva_print(" query=");
        neva_print_int((uint64_t)(int64_t)query_status);
        neva_print(" before=");
        neva_print_int(before.generation);
        neva_print(" after=");
        neva_print_int(query_status == NEVA_STATUS_OK ? after.generation : 0);
        neva_putc('\n');
    }
    if (resolved.handle) (void)sys_handle_close(resolved.handle);
    return valid ? 0 : -7;
}
