#include "initd_app_internal.h"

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
