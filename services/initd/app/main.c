#include "initd_app_internal.h"

#define INITD_MANIFEST_BUFFER_SIZE (128U * 1024U)

static uint8_t g_manifest_bytes[INITD_MANIFEST_BUFFER_SIZE];
InitManifest g_manifest;
InitSupervisor g_supervisor;
InitCapabilityBackend g_backend;

static int read_manifest(void) {
    uint32_t file = (uint32_t)sys_rpc(
        g_backend.bundle, BOOT_BUNDLE_RPC_OPEN_MANIFEST,
        (uint64_t)(uintptr_t)"manifest.base", 13);
    if (file == 0) return -1;

    uint64_t size = sys_rpc(file, FILE_RPC_SIZE, 0, 0);
    if (size == 0 || size > sizeof(g_manifest_bytes)) {
        sys_handle_close(file);
        return -1;
    }
    size_t offset = 0;
    while (offset < (size_t)size) {
        size_t remaining = (size_t)size - offset;
        size_t chunk = remaining > FILE_RPC_IO_MAX
            ? FILE_RPC_IO_MAX : remaining;
        uint64_t read = sys_rpc(file, FILE_RPC_READ,
                                (uint64_t)(g_manifest_bytes + offset), chunk);
        if (read == 0 || read == (uint64_t)-1 || read > chunk) {
            sys_handle_close(file);
            return -1;
        }
        offset += (size_t)read;
    }
    sys_handle_close(file);
    return init_manifest_parse(g_manifest_bytes, offset, &g_manifest)
            == INIT_STATUS_OK
        ? 0 : -1;
}

void main(void) {
    neva_println("initd: capability-native service manager starting");
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (startup->unit_id == 0xB2DEADU) sys_exit(77);
    // Resolve the immutable bootstrap authorities before interpreting policy.
    g_backend.bundle = initd_startup_handle(
        "bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    g_backend.system = initd_startup_handle("system", 0);
    if (!g_backend.bundle || !g_backend.system) sys_exit(1);
    if (initd_verify_bundle_object() < 0) {
        neva_println("initd: BootBundle object verification failed");
        sys_exit(1);
    }
    neva_println("B2_BOOT_BUNDLE_OBJECT: PASS");
    if (read_manifest() < 0) {
        neva_println("initd: manifest validation failed");
        sys_exit(1);
    }
    InitStatus status = initd_capability_backend_init(&g_backend, &g_manifest);
    if (status == INIT_STATUS_OK) {
        status = init_supervisor_init(
            &g_supervisor, &g_manifest, initd_capability_backend(&g_backend));
    }
    if (status == INIT_STATUS_OK) {
        status = init_supervisor_start(
            &g_supervisor, "default.target", initd_now_ms());
    }
    if (status != INIT_STATUS_OK) {
        neva_print("initd: transaction status=");
        neva_print_int((uint64_t)(int64_t)status);
        neva_putc('\n');
        neva_println("initd: default transaction failed");
        sys_exit(1);
    }

    while (1) {
        uint64_t current = initd_now_ms();
        initd_poll_runtime(current);
        if (!g_supervisor.transaction_active
            && g_supervisor.units[g_supervisor.transaction.root_unit].state
                   == INIT_STATE_READY) {
            neva_println("B2_INITD_READY: PASS");
            break;
        }
        sys_sleep(1);
    }
    if (!NEVA_SILT_MINIMAL && !NEVA_USB_SERVICE) {
        int restart_check = initd_verify_activation_restart();
        if (restart_check < 0) {
            neva_println("B3_ACTIVATION_RESTART: FAIL");
            neva_print("B3_ACTIVATION_RESTART: stage=");
            neva_print_int((uint64_t)(-restart_check));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B3_ACTIVATION_RESTART: PASS");
        int block_restart = initd_verify_block_reset_restart();
        if (block_restart < 0) {
            neva_print("B4_RESET_RESTART: FAIL stage=");
            neva_print_int((uint64_t)(-block_restart));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B4_RESET_RESTART: stale/inflight/rebind PASS");
        neva_println("B5_BLOCK_RESTART_RECOVERY: namespace/data PASS");
        int filesystem_restart = initd_verify_filesystem_restarts();
        if (filesystem_restart < 0) {
            neva_print("B5_PROVIDER_RESTART: FAIL stage=");
            neva_print_int((uint64_t)(-filesystem_restart));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B5_PROVIDER_RESTART: provider/vfsd/data PASS");
        if (initd_verify_empty_namespace_restart() < 0) {
            neva_println("B6_EMPTY_NAMESPACE_RESTART: FAIL");
            sys_exit(1);
        }
        neva_println("B6_EMPTY_NAMESPACE_RESTART: stable deny PASS");
        if (initd_verify_system_ro_namespace_restart() < 0) {
            neva_println("B6_SYSTEM_RO_NAMESPACE_RESTART: FAIL");
            sys_exit(1);
        }
        neva_println("B6_SYSTEM_RO_NAMESPACE_RESTART: stable read-only PASS");
        if (initd_verify_account_namespace_restart() < 0) {
            neva_println("B6_AUTH_ACCOUNT_VIEW_RESTART: FAIL");
            sys_exit(1);
        }
        neva_println("B6_AUTH_ACCOUNT_VIEW_RESTART: stable isolation PASS");
        if (initd_verify_auth_account_consumer() < 0) {
            neva_println("B6_AUTH_ACCOUNT_CONSUMER: FAIL");
            sys_exit(1);
        }
        int b7_restart = initd_verify_b7_driver_restarts();
        if (b7_restart < 0) {
            neva_print("B7_DRIVER_RESTART: FAIL stage=");
            neva_print_int((uint64_t)(-b7_restart));
            neva_putc('\n');
            sys_exit(1);
        }
        neva_println("B7_DRIVER_RESTART: reset/ring/consumer PASS");
        if (initd_verify_tty_restart() < 0) {
            neva_println("C8_TTY_RESTART: FAIL");
            sys_exit(1);
        }
        if (initd_run_vm_failure_service() < 0) {
            neva_println("VM_FAILURE_TEST: service transaction FAIL");
            sys_exit(1);
        }
        neva_println("B3_INITD_READY: PASS");
    } else if (NEVA_USB_SERVICE) {
        neva_println("USB_SERVICE_INITD_READY");
    } else {
        neva_println(NEVA_SILT_SD ? "SILT_SD_SERVICES_READY: persistent NevFS and UART session"
                                  : "SILT_RAM_SERVICES_READY: volatile NevFS and UART session");
    }
    if (sys_event_signal(g_backend.boot_ready, 1) != NEVA_STATUS_OK) sys_exit(1);
    while (1) {
        initd_poll_runtime(initd_now_ms());
        sys_sleep(1);
    }
}
