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

static int read_configured_target(char* out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    int vfsd_unit = init_manifest_find_unit(&g_manifest, "vfsd.service");
    if (vfsd_unit < 0 || !g_backend.activation_port[vfsd_unit]) return 0;

    uint32_t sysro = initd_mint_remote_v2(
        g_backend.activation_port[vfsd_unit],
        NEVA_OBJECT_TYPE_NAMESPACE_VIEW,
        NEVA_NAMESPACE_INTERFACE_ID,
        NEVA_NAMESPACE_SYSTEM_RO_VIEW_BASE + 1U,
        (1U << (NAMESPACE_RPC_QUERY - 1U))
            | (1U << (NAMESPACE_RPC_RESOLVE - 1U)),
        NEVA_REMOTE_FLAG_ALLOW_ASYNC);
    if (!sysro) return 0;

    static const char path[] = "/etc/conf.d/default-target";
    size_t path_length = sizeof(path) - 1U;
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + sizeof(path)] = { 0 };
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .requested_rights = HANDLE_RIGHT_READ_DATA
            | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_RPC
            | HANDLE_RIGHT_TRANSFER,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult opened = sys_service_call(
        sysro, NAMESPACE_RPC_RESOLVE,
        (uint64_t)(uintptr_t)payload, 0, 0,
        (uint32_t)(sizeof(*resolve) + path_length),
        NEVA_DEADLINE_INFINITE);

    int found = 0;
    if (opened.status == NEVA_STATUS_OK && opened.handle) {
        NevaRemoteFileInfoV1 info = { 0 };
        NevaServiceResult query = sys_service_call(
            opened.handle, REMOTE_FILE_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
            NEVA_DEADLINE_INFINITE);
        if (query.status == NEVA_STATUS_OK
            && info.magic == NEVA_FILE_INFO_MAGIC
            && info.version == NEVA_FILESYSTEM_ABI_VERSION
            && info.size == sizeof(info)
            && info.byte_size > 0 && info.byte_size < 128) {
            uint32_t shm = sys_shm_create(4096);
            uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
            uint32_t transfer = (shm && mapping && mapping != (void*)-1)
                ? sys_handle_dup(shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                                          | HANDLE_RIGHT_TRANSFER)
                : 0;
            NevaFileIoV1 io = {
                .magic = NEVA_FILE_IO_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(io),
                .data_region_handle = transfer,
                .offset = 0,
                .data_length = (uint32_t)info.byte_size,
                .expected_change_generation = info.change_generation,
                .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
            };
            NevaServiceResult read = transfer
                ? sys_service_call(
                      opened.handle, REMOTE_FILE_RPC_READ_AT,
                      (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
                      NEVA_DEADLINE_INFINITE)
                : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
            if (transfer) (void)sys_handle_close(transfer);
            if (read.status == NEVA_STATUS_OK) {
                char raw[128];
                size_t raw_len = (size_t)info.byte_size;
                memcpy(raw, mapping, raw_len);
                raw[raw_len] = '\0';
                size_t pos = 0;
                while (pos < raw_len) {
                    while (pos < raw_len
                           && (raw[pos] == ' ' || raw[pos] == '\t'
                               || raw[pos] == '\r' || raw[pos] == '\n')) {
                        pos++;
                    }
                    if (pos >= raw_len) break;
                    if (raw[pos] == '#') {
                        while (pos < raw_len && raw[pos] != '\n') pos++;
                        continue;
                    }
                    size_t end = pos;
                    while (end < raw_len && raw[end] != '\n'
                           && raw[end] != '\r') {
                        end++;
                    }
                    while (end > pos
                           && (raw[end - 1U] == ' '
                               || raw[end - 1U] == '\t')) {
                        end--;
                    }
                    if (end > pos && (end - pos) < out_cap) {
                        memcpy(out, raw + pos, end - pos);
                        out[end - pos] = '\0';
                        found = 1;
                    }
                    break;
                }
            }
            if (mapping && mapping != (void*)-1) (void)sys_shm_unmap(shm);
            else if (shm) (void)sys_handle_close(shm);
        }
        (void)sys_handle_close(opened.handle);
    }
    (void)sys_handle_close(sysro);
    return found;
}

static void run_target_until_ready(const char* target_name) {
    InitStatus status = init_supervisor_start(
        &g_supervisor, target_name, initd_now_ms());
    if (status != INIT_STATUS_OK) {
        initd_log_u64(INITD_LOG_ERR, "initd: transaction status=",
                      (uint64_t)(int64_t)status);
        initd_log_kv(INITD_LOG_ERR,
                     "initd: target transaction failed unit=", target_name);
        sys_exit(1);
    }
    uint16_t root = g_supervisor.transaction.root_unit;
    while (1) {
        uint64_t current = initd_now_ms();
        initd_poll_runtime(current);
        if (!g_supervisor.transaction_active
            && g_supervisor.units[root].state == INIT_STATE_READY) {
            break;
        }
        // Event-driven wait on control_event + child exit events + unit
        // deadlines replaces the 2 ms boot poll loop (SILT-H40).
        initd_capability_wait_runtime(&g_backend, &g_supervisor, 50U);
    }
    if (g_manifest.units[root].kind == INIT_UNIT_TARGET) {
        initd_log_kv(INITD_LOG_OK, "initd: reached target ", target_name);
    }
}

void main(void) {
    initd_log_info("initd: capability-native service manager starting");
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (startup->unit_id == 0xB2DEADU) sys_exit(77);
    // Resolve the immutable bootstrap authorities before interpreting policy.
    g_backend.bundle = initd_startup_handle(
        "bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    g_backend.system = initd_startup_handle("system", 0);
    if (!g_backend.bundle || !g_backend.system) sys_exit(1);
    if (initd_verify_bundle_object() < 0) {
        initd_log_err("initd: BootBundle object verification failed");
        sys_exit(1);
    }
    initd_log_ok("BOOT_BUNDLE_OBJECT: PASS");
    if (read_manifest() < 0) {
        initd_log_err("initd: manifest validation failed");
        sys_exit(1);
    }
    InitStatus status = initd_capability_backend_init(&g_backend, &g_manifest);
    if (status == INIT_STATUS_OK) {
        status = init_supervisor_init(
            &g_supervisor, &g_manifest, initd_capability_backend(&g_backend));
    }
    if (status != INIT_STATUS_OK) {
        initd_log_u64(INITD_LOG_ERR, "initd: transaction status=",
                      (uint64_t)(int64_t)status);
        initd_log_err("initd: default transaction failed");
        sys_exit(1);
    }

    if (init_manifest_find_unit(&g_manifest, "sysinit.target") >= 0) {
        // Bring up vfsd.service first (which pulls nevfsfs.service) to read
        // /etc/conf.d/default-target without stalling parallel services behind
        // a full sysinit.target barrier (SILT-C04).
        if (g_backend.vfsd_unit >= 0) {
            run_target_until_ready("vfsd.service");
        } else {
            run_target_until_ready("sysinit.target");
        }
        char configured[64];
        const char* target_name = "default.target";
        if (read_configured_target(configured, sizeof(configured))) {
            int idx = init_manifest_find_unit(&g_manifest, configured);
            if (idx >= 0 && g_manifest.units[idx].kind == INIT_UNIT_TARGET) {
                target_name = configured;
            } else {
                initd_log_kv(
                    INITD_LOG_WARN,
                    "initd: invalid configured target, falling back to default.target: ",
                    configured);
            }
        }
        initd_log_kv(INITD_LOG_INFO, "initd: boot target=", target_name);
        run_target_until_ready(target_name);
        initd_log_ok("INITD_READY: PASS");
    } else {
        run_target_until_ready("default.target");
        initd_log_ok("INITD_READY: PASS");
    }
    if (!NEVA_SILT_MINIMAL && !NEVA_USB_SERVICE) {
        int restart_check = initd_verify_activation_restart();
        if (restart_check < 0) {
            initd_log_err("ACTIVATION_RESTART: FAIL");
            initd_log_u64(INITD_LOG_ERR, "ACTIVATION_RESTART: stage=",
                          (uint64_t)(-restart_check));
            sys_exit(1);
        }
        initd_log_ok("ACTIVATION_RESTART: PASS");
        int filesystem_restart = initd_verify_filesystem_restarts();
        if (filesystem_restart < 0) {
            initd_log_u64(INITD_LOG_ERR, "PROVIDER_RESTART: FAIL stage=",
                          (uint64_t)(-filesystem_restart));
            sys_exit(1);
        }
        initd_log_ok("PROVIDER_RESTART: provider/vfsd/data PASS");
        if (initd_verify_empty_namespace_restart() < 0) {
            initd_log_err("EMPTY_NAMESPACE_RESTART: FAIL");
            sys_exit(1);
        }
        initd_log_ok("EMPTY_NAMESPACE_RESTART: stable deny PASS");
        if (initd_verify_system_ro_namespace_restart() < 0) {
            initd_log_err("SYSTEM_RO_NAMESPACE_RESTART: FAIL");
            sys_exit(1);
        }
        initd_log_ok("SYSTEM_RO_NAMESPACE_RESTART: stable read-only PASS");
        if (initd_verify_account_namespace_restart() < 0) {
            initd_log_err("AUTH_ACCOUNT_VIEW_RESTART: FAIL");
            sys_exit(1);
        }
        initd_log_ok("AUTH_ACCOUNT_VIEW_RESTART: stable isolation PASS");
        if (initd_verify_auth_account_consumer() < 0) {
            initd_log_err("AUTH_ACCOUNT_CONSUMER: FAIL");
            sys_exit(1);
        }
        if (initd_verify_tty_restart() < 0) {
            initd_log_err("TTY_RESTART: FAIL");
            sys_exit(1);
        }
        if (initd_run_vm_failure_service() < 0) {
            initd_log_err("VM_FAILURE_TEST: service transaction FAIL");
            sys_exit(1);
        }
        initd_log_ok("INITD_SERVICES_READY: PASS");
    } else if (NEVA_USB_SERVICE) {
        initd_log_ok("USB_SERVICE_INITD_READY");
    } else {
        initd_log_ok(
            NEVA_SILT_SD ? "SILT_SD_SERVICES_READY: persistent NevFS and UART session"
                         : "SILT_RAM_SERVICES_READY: volatile NevFS and UART session");
    }
    if (sys_event_signal(g_backend.boot_ready, 1) != NEVA_STATUS_OK) sys_exit(1);
    while (1) {
        initd_capability_wait_runtime(&g_backend, &g_supervisor, 250U);
        uint64_t current = initd_now_ms();
        initd_capability_poll_controls_timeout(
            &g_backend, &g_supervisor, current, 0U);
        if (g_backend.power_action != 0) {
            initd_capability_execute_power_action(&g_backend, &g_supervisor);
        }
        initd_capability_poll_processes(&g_backend, &g_supervisor, current);
        (void)init_supervisor_step(&g_supervisor, current);
        if (g_backend.power_action != 0) {
            initd_capability_execute_power_action(&g_backend, &g_supervisor);
        }
    }
}
