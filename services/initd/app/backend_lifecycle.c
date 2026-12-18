#include "initd_app_internal.h"

static InitStatus capability_start(void* opaque, const InitManifest* manifest,
                                   uint16_t unit, uint32_t generation,
                                   uint64_t* process_cookie) {
    InitCapabilityBackend* context = (InitCapabilityBackend*)opaque;
    if (!context || !manifest || !process_cookie || unit >= manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    const InitUnit* definition = &manifest->units[unit];
    if (definition->kind == INIT_UNIT_ENDPOINT
        || definition->kind == INIT_UNIT_MOUNT) {
        *process_cookie = ++context->virtual_cookie;
        return INIT_STATUS_OK;
    }
    if (definition->kind != INIT_UNIT_SERVICE) return INIT_STATUS_BAD_STATE;

    int is_named = initd_unit_executable_is(manifest, unit, "named");
    int is_sessiond = initd_unit_executable_is(manifest, unit, "sessiond");
    uint32_t session_executable = 0;

    const char* executable_name = init_manifest_string(
        manifest, definition->executable);
    if (!executable_name) return INIT_STATUS_CORRUPT;
    int64_t executable = (int64_t)sys_rpc(
        context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)executable_name, definition->executable.length);
    if (executable <= 0 || executable > UINT32_MAX) {
        initd_log_kv(INITD_LOG_ERR, "initd: executable open failed unit=",
                     executable_name);
        return INIT_STATUS_BACKEND;
    }

    uint32_t flags = (definition->flags & INITD_UNIT_FLAG_CRITICAL)
        ? NEVA_DOMAIN_FLAG_CRITICAL : 0;
    int vm_failure = initd_unit_name_is(manifest, unit, "vm-failure.service");
    uint32_t max_processes = vm_failure ? 3U
        : (initd_unit_name_is(manifest, unit, "vfs-client.service")
           || (NEVA_USB_SERVICE
               && initd_unit_name_is(manifest, unit, "usbcheck.service")))
              ? 2U : 1U;
    uint32_t domain = initd_create_domain(
        context->factory, flags, max_processes);
    if (!domain) {
        initd_log_kv(INITD_LOG_ERR, "initd: domain create failed unit=",
                     executable_name);
        (void)sys_handle_close((uint32_t)executable);
        return INIT_STATUS_BACKEND;
    }

    _Alignas(8) uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES];
    memset(blob, 0, sizeof(blob));
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = (uint32_t)executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .arguments_length = definition->argv.length == 0
            ? 0 : (uint32_t)definition->argv.length + 1U,
        .argument_count = definition->argv.length == 0 ? 0 : 1,
        .bindings_offset = sizeof(*spec)
            + (definition->argv.length == 0
                   ? 0 : (uint32_t)definition->argv.length + 1U),
        .unit_id = unit + 1U,
        .instance_generation = generation,
    };
    if (definition->argv.length != 0) {
        const char* argv = init_manifest_string(manifest, definition->argv);
        if (!argv) goto fail;
        memcpy(blob + spec->arguments_offset, argv, definition->argv.length);
        blob[spec->arguments_offset + definition->argv.length] = '\0';
    }
    uint32_t name_cursor = spec->bindings_offset
        + NEVA_SPAWN_MAX_HANDLES * sizeof(NevaSpawnHandleV1);
    uint16_t binding_count = 0;
    if (context->activation_port[unit] != NEVA_INVALID_HANDLE
        && initd_append_binding(blob, &binding_count, &name_cursor,
                                context->activation_port[unit],
                                HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                                    | HANDLE_RIGHT_INSPECT,
                                NEVA_SPAWN_TRANSFER_COPY, "activation", 10)
               != INIT_STATUS_OK) {
        goto fail;
    }
    if (is_named) {
        static const char* port_names[] = {
            "public.port", "system.port", "admin.port",
        };
        static const size_t port_name_lengths[] = { 11, 11, 10 };
        for (uint32_t view = 0; view < 3; view++) {
            if (initd_append_binding(blob, &binding_count, &name_cursor,
                                     context->catalog_port[view],
                                     HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                                         | HANDLE_RIGHT_INSPECT,
                                     NEVA_SPAWN_TRANSFER_COPY, port_names[view],
                                     port_name_lengths[view])
                != INIT_STATUS_OK) {
                goto fail;
            }
        }
        static const char* service_names[] = { "auth", "tcpip" };
        static const char* executable_names[] = {
            "authd", "tcpipd",
        };
        static const size_t service_name_lengths[] = { 4, 5 };
        for (uint32_t service = 0; service < 2; service++) {
            int service_unit = -1;
            for (uint16_t candidate = 0;
                 candidate < manifest->unit_count; candidate++) {
                if (initd_unit_executable_is(
                        manifest, candidate, executable_names[service])) {
                    service_unit = candidate;
                    break;
                }
            }
            if (service_unit < 0 && NEVA_SILT_MINIMAL) continue;
            if (service_unit < 0
                || context->activation_remote[service_unit]
                       == NEVA_INVALID_HANDLE
                || initd_append_binding(
                       blob, &binding_count, &name_cursor,
                       context->activation_remote[service_unit],
                       HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                           | HANDLE_RIGHT_TRANSFER,
                       NEVA_SPAWN_TRANSFER_COPY, service_names[service],
                       service_name_lengths[service]) != INIT_STATUS_OK) {
                goto fail;
            }
        }
        if (context->power_remote != NEVA_INVALID_HANDLE
            && initd_append_binding(
                   blob, &binding_count, &name_cursor,
                   context->power_remote,
                   HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                       | HANDLE_RIGHT_TRANSFER,
                   NEVA_SPAWN_TRANSFER_COPY, "power", 5) != INIT_STATUS_OK) {
            goto fail;
        }
    }
    if (definition->service_type == INIT_SERVICE_NOTIFY
        && initd_append_binding(blob, &binding_count, &name_cursor,
                                context->control_remote,
                                HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                                NEVA_SPAWN_TRANSFER_COPY, "control", 7)
               != INIT_STATUS_OK) {
        goto fail;
    }
    uint32_t filesystem_root = context->unit_namespace[unit];
    if (filesystem_root
        && initd_append_binding(
               blob, &binding_count, &name_cursor,
               filesystem_root,
               HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                   | (is_sessiond ? HANDLE_RIGHT_TRANSFER : 0),
               NEVA_SPAWN_TRANSFER_COPY, "fs.root", 7) != INIT_STATUS_OK) {
        goto fail;
    }
    if (is_sessiond) {
        if (!context->job_control[unit]) {
            NevaJobControlCreateV1 job_create = {
                .magic = NEVA_JOB_CONTROL_CREATE_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(job_create),
                .max_groups = NEVA_JOB_CONTROL_MAX_GROUPS,
                .max_members = NEVA_PROCESS_GROUP_MAX_MEMBERS,
            };
            int64_t job_control = (int64_t)sys_rpc(
                context->factory, PROCESS_FACTORY_RPC_CREATE_JOB_CONTROL,
                (uint64_t)(uintptr_t)&job_create, sizeof(job_create));
            if (job_control <= 0 || job_control > UINT32_MAX) goto fail;
            context->job_control[unit] = (uint32_t)job_control;
        }
        if ((initd_unit_name_is(manifest, unit, "shell.service")
             || initd_unit_name_is(manifest, unit, "ly.service"))
            && initd_append_binding(
                   blob, &binding_count, &name_cursor, context->boot_ready,
                   HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
                   NEVA_SPAWN_TRANSFER_COPY, "boot.ready", 10)
                   != INIT_STATUS_OK) {
            goto fail;
        }
        static const char shell_name[] = "shell";
        int64_t opened = (int64_t)sys_rpc(
            context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
            (uint64_t)(uintptr_t)shell_name, sizeof(shell_name) - 1U);
        if (opened <= 0 || opened > UINT32_MAX) goto fail;
        session_executable = (uint32_t)opened;
        if (initd_append_binding(
                blob, &binding_count, &name_cursor, session_executable,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
                    | HANDLE_RIGHT_EXECUTE_MAP | HANDLE_RIGHT_TRANSFER,
                NEVA_SPAWN_TRANSFER_COPY, "session.exec", 12)
                != INIT_STATUS_OK) {
            goto fail;
        }
        if (initd_append_binding(
                blob, &binding_count, &name_cursor, context->job_control[unit],
                HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_INSPECT
                    | HANDLE_RIGHT_TRANSFER,
                NEVA_SPAWN_TRANSFER_COPY, "job.control", 11)
                != INIT_STATUS_OK) {
            goto fail;
        }
    }
    if (initd_unit_name_is(manifest, unit, "vm-failure.service")
        && initd_append_binding(
               blob, &binding_count, &name_cursor, (uint32_t)executable,
               HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC | HANDLE_RIGHT_EXECUTE
                   | HANDLE_RIGHT_EXECUTE_MAP,
               NEVA_SPAWN_TRANSFER_COPY, "exec", 4) != INIT_STATUS_OK) {
        goto fail;
    }
    for (uint16_t index = 0; index < manifest->capability_count; index++) {
        const InitCapability* capability = &manifest->capabilities[index];
        if (capability->unit != unit) continue;
        uint32_t source = 0;
        const char* local = init_manifest_string(manifest, capability->name);
        if (!local
            || initd_provider_handle(context, manifest, capability, &source)
                   < 0) {
            if ((capability->flags & INITD_CAPABILITY_FLAG_OPTIONAL) != 0) {
                continue;
            }
            goto fail;
        }
        uint8_t transfer = (capability->flags & INITD_CAPABILITY_FLAG_MOVE) != 0
            ? NEVA_SPAWN_TRANSFER_MOVE : NEVA_SPAWN_TRANSFER_COPY;
        if (initd_append_binding(blob, &binding_count, &name_cursor, source,
                                 capability->rights, transfer, local,
                                 capability->name.length) != INIT_STATUS_OK) {
            goto fail;
        }
    }
    spec->binding_count = binding_count;
    uint32_t temporary_names = spec->bindings_offset
        + NEVA_SPAWN_MAX_HANDLES * sizeof(NevaSpawnHandleV1);
    uint32_t final_names = spec->bindings_offset
        + binding_count * sizeof(NevaSpawnHandleV1);
    uint32_t names_length = name_cursor - temporary_names;
    for (uint32_t index = 0; index < names_length; index++) {
        blob[final_names + index] = blob[temporary_names + index];
    }
    for (uint16_t index = 0; index < binding_count; index++) {
        NevaSpawnHandleV1 entry;
        size_t off = spec->bindings_offset + (size_t)index * sizeof(entry);
        memcpy(&entry, blob + off, sizeof(entry));
        entry.name_offset -= temporary_names - final_names;
        memcpy(blob + off, &entry, sizeof(entry));
    }
    spec->names_offset = final_names;
    spec->names_length = names_length;
    spec->total_size = final_names + names_length;
    int64_t process = sys_factory_spawn(context->factory, blob, spec->total_size);
    if (session_executable) (void)sys_handle_close(session_executable);
    (void)sys_handle_close((uint32_t)executable);
    if (process <= 0 || process > UINT32_MAX) {
        initd_log_kv_i64(INITD_LOG_ERR, "initd: spawn failed unit=",
                         executable_name, " status=", process);
        (void)sys_handle_close(domain);
        return INIT_STATUS_BACKEND;
    }
    if (is_sessiond) {
        context->user_factory[unit] = 0;
        context->session_autologin = 0;
    }
    context->domain[unit] = domain;
    context->process[unit] = (uint32_t)process;
    NevaProcessInfoV1 process_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            context->process[unit], PROCESS_RPC_QUERY,
            (uint64_t)(uintptr_t)&process_info, sizeof(process_info))
            != NEVA_STATUS_OK
        || process_info.process_id == 0) {
        goto spawned_fail;
    }
    context->process_pid[unit] = process_info.process_id;
    (void)sys_handle_close(domain);
    context->domain[unit] = 0;
    *process_cookie = (uint32_t)process;
    initd_log_kv(INITD_LOG_INFO, "initd: start unit=",
                 init_manifest_string(manifest, definition->name));
    return INIT_STATUS_OK;

spawned_fail:
    (void)sys_rpc(context->process[unit], PROCESS_RPC_TERMINATE,
                  INIT_RESULT_SIGNAL, 0);
    (void)sys_handle_close(context->process[unit]);
    (void)sys_handle_close(domain);
    context->process[unit] = 0;
    return INIT_STATUS_BACKEND;

fail:
    initd_log_kv(INITD_LOG_ERR, "initd: binding failed unit=",
                 executable_name);
    (void)sys_handle_close((uint32_t)executable);
    if (session_executable) (void)sys_handle_close(session_executable);
    if (is_sessiond && context->user_factory[unit]) {
        (void)sys_handle_close(context->user_factory[unit]);
        context->user_factory[unit] = 0;
    }
    if (is_sessiond && context->session_autologin) {
        (void)sys_handle_close(context->session_autologin);
        context->session_autologin = 0;
    }
    (void)sys_handle_close(domain);
    return INIT_STATUS_BACKEND;
}

static InitStatus capability_stop(void* opaque, uint16_t unit,
                                  uint32_t generation,
                                  uint64_t process_cookie, int force) {
    (void)generation;
    InitCapabilityBackend* context = (InitCapabilityBackend*)opaque;
    if (!context || unit >= INITD_MAX_UNITS || process_cookie == 0) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    if (context->process[unit] == 0) return INIT_STATUS_OK;
    uint32_t method = force ? PROCESS_RPC_TERMINATE : PROCESS_RPC_SIGNAL;
    uint64_t argument = force ? INIT_RESULT_SIGNAL : SIGTERM;
    return (NevaStatus)(int64_t)sys_rpc(
        context->process[unit], method, argument, 0) == NEVA_STATUS_OK
        ? INIT_STATUS_OK : INIT_STATUS_BACKEND;
}

static int capability_enter_rescue(InitCapabilityBackend* context) {
    if (context->rescue_process != 0) return 0;
    static const char rescue_name[] = "rescue";
    int64_t executable = (int64_t)sys_rpc(
        context->bundle, BOOT_BUNDLE_RPC_OPEN_EXECUTABLE,
        (uint64_t)(uintptr_t)rescue_name, sizeof(rescue_name) - 1U);
    if (executable <= 0 || executable > UINT32_MAX) return -1;

    uint32_t domain = initd_create_domain(
        context->factory, NEVA_DOMAIN_FLAG_CRITICAL, 1);
    if (!domain) {
        (void)sys_handle_close((uint32_t)executable);
        return -1;
    }

    _Alignas(8) uint8_t blob[sizeof(NevaSpawnSpecV1) + sizeof(NevaSpawnHandleV1) + 7U] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint32_t name_offset = sizeof(*spec) + sizeof(NevaSpawnHandleV1);
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .total_size = sizeof(blob),
        .executable_handle = (uint32_t)executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .binding_count = 1,
        .names_offset = name_offset,
        .names_length = 7,
        .unit_id = UINT32_MAX,
        .instance_generation = 1,
    };
    NevaSpawnHandleV1 entry = {
        .source_handle = context->console,
        .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = 7,
        .name_offset = name_offset,
    };
    memcpy(blob + spec->bindings_offset, &entry, sizeof(entry));
    memcpy(blob + name_offset, "console", 7);
    int64_t process = sys_factory_spawn(context->factory, blob, sizeof(blob));
    (void)sys_handle_close((uint32_t)executable);
    if (process <= 0 || process > UINT32_MAX) {
        (void)sys_handle_close(domain);
        return -1;
    }
    context->rescue_process = (uint32_t)process;
    context->rescue_domain = domain;
    return 0;
}

static void capability_terminal_action(void* opaque, uint16_t unit,
                                       InitCriticalAction action,
                                       InitUnitResult result) {
    InitCapabilityBackend* context = (InitCapabilityBackend*)opaque;
    initd_log_terminal_action((uint16_t)(unit + 1U), (uint64_t)action,
                                (uint64_t)result);
    if (action == INIT_CRITICAL_RESCUE) {
        if (capability_enter_rescue(context) == 0) {
            initd_log_warn("RESCUE_TARGET: ENTERED");
        } else {
            initd_log_err("RESCUE_TARGET: FAILED");
        }
    }
}

static const InitBackendVTable capability_vtable = {
    .start = capability_start,
    .request_stop = capability_stop,
    .terminal_action = capability_terminal_action,
};

InitBackend initd_capability_backend(InitCapabilityBackend* context) {
    return (InitBackend){ .vtable = &capability_vtable, .context = context };
}

void initd_capability_poll_controls_timeout(InitCapabilityBackend* context,
                                            InitSupervisor* supervisor,
                                            uint64_t now_ms,
                                            uint64_t timeout_ms) {
    if (!context || !supervisor) return;
    uint32_t binding = context->control_binding;
    if (!binding) return;
    uint64_t receive_now = sys_rpc(
        context->system, SYSTEM_RPC_UPTIME, 0, 0);
    NevaServiceInvocation invocation = sys_service_recv(
        binding, (receive_now + timeout_ms) * 1000000ULL);
    if (invocation.status != NEVA_STATUS_OK) return;
    if (invocation.method == INITD_CONTROL_POWEROFF
        || invocation.method == INITD_CONTROL_REBOOT
        || invocation.method == INITD_CONTROL_HALT) {
        int64_t reply_status;
        if (invocation.caller_euid != 0U && invocation.caller_euid != 1000U) {
            reply_status = NEVA_STATUS_ACCESS_DENIED;
        } else if (context->power_action != 0) {
            reply_status = INIT_STATUS_BUSY;
        } else {
            context->power_action = (uint8_t)(
                invocation.method == INITD_CONTROL_REBOOT ? 2U
                : (invocation.method == INITD_CONTROL_HALT ? 3U : 1U));
            context->power_force = (uint8_t)(
                (invocation.arg0 & INITD_POWER_FLAG_FORCE) != 0U);
            reply_status = NEVA_STATUS_OK;
        }
        (void)sys_service_reply(binding, invocation.invocation,
                                (uint64_t)reply_status, 0);
        return;
    }
    InitStatus status = INIT_STATUS_STALE;
    if (invocation.arg0 > 0
        && invocation.arg0 <= supervisor->manifest->unit_count) {
        uint16_t unit = (uint16_t)invocation.arg0 - 1U;
        if (context->process_pid[unit] == invocation.caller_pid) {
            if (invocation.method == INITD_CONTROL_READY) {
                status = init_supervisor_notify_ready(
                    supervisor, unit, (uint32_t)invocation.arg1, now_ms);
            } else if (invocation.method == INITD_CONTROL_WATCHDOG) {
                status = init_supervisor_notify_watchdog(
                    supervisor, unit, (uint32_t)invocation.arg1, now_ms);
            } else {
                status = INIT_STATUS_INVALID_ARGUMENT;
            }
        }
        if (status == INIT_STATUS_OK && invocation.method == INITD_CONTROL_READY) {
            initd_log_kv(INITD_LOG_OK, "initd: ready unit=",
                         init_manifest_string(
                             supervisor->manifest,
                             supervisor->manifest->units[unit].name));
        }
    }
    (void)sys_service_reply(binding, invocation.invocation,
                            (uint64_t)(int64_t)status, 0);
}

void initd_capability_poll_controls(InitCapabilityBackend* context,
                                    InitSupervisor* supervisor,
                                    uint64_t now_ms) {
    initd_capability_poll_controls_timeout(context, supervisor, now_ms, 1U);
}

void initd_capability_poll_processes(InitCapabilityBackend* context,
                                     InitSupervisor* supervisor,
                                     uint64_t now_ms) {
    if (!context || !supervisor) return;
    for (uint16_t unit = 0; unit < supervisor->manifest->unit_count; unit++) {
        uint32_t process = context->process[unit];
        if (!process) continue;
        NevaProcessInfoV1 info;
        if ((NevaStatus)(int64_t)sys_rpc(
                process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                sizeof(info)) != NEVA_STATUS_OK
            || info.state != NEVA_PROCESS_EXITED) {
            continue;
        }
        NevaWaitResult waited = sys_wait_capability(
            process, WAIT_REPORT_EXITED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE);
        if (waited.status == NEVA_STATUS_WOULD_BLOCK) continue;
        if (waited.status != NEVA_STATUS_OK
            || waited.kind != WAIT_KIND_EXITED
            || waited.child_pid != info.process_id) {
            continue;
        }
        InitUnitResult result = info.exit_status == 0
            ? INIT_RESULT_SUCCESS : INIT_RESULT_EXIT_CODE;
        uint32_t generation = supervisor->units[unit].generation;
        (void)sys_handle_close(process);
        if (context->domain[unit]) {
            (void)sys_handle_close(context->domain[unit]);
        }
        context->process[unit] = 0;
        context->process_pid[unit] = 0;
        context->domain[unit] = 0;
        (void)init_supervisor_notify_exit(
            supervisor, unit, generation, result, now_ms);
        initd_log_kv(INITD_LOG_INFO, "initd: exit unit=",
                     init_manifest_string(
                         supervisor->manifest,
                         supervisor->manifest->units[unit].name));
    }
}

static int is_infra_service(const InitManifest* manifest, uint16_t unit) {
    return initd_unit_executable_is(manifest, unit, "fsd")
        || initd_unit_executable_is(manifest, unit, "vfsd")
        || initd_unit_executable_is(manifest, unit, "named")
        || initd_unit_executable_is(manifest, unit, "authd")
        || initd_unit_executable_is(manifest, unit, "ttyd")
        || initd_unit_executable_is(manifest, unit, "tcpipd");
}

static void stop_unit_group(InitCapabilityBackend* context,
                            InitSupervisor* supervisor,
                            const uint8_t* selected, uint64_t budget_ms) {
    uint16_t count = supervisor->manifest->unit_count;
    int any = 0;
    for (uint16_t u = 0; u < count; u++) {
        if (!selected[u] || context->process[u] == 0) continue;
        (void)sys_rpc(context->process[u], PROCESS_RPC_SIGNAL, SIGTERM, 0);
        any = 1;
    }
    if (!any) return;

    uint64_t deadline = sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0)
        + budget_ms;
    while (sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0) < deadline) {
        initd_capability_poll_processes(context, supervisor, initd_now_ms());
        int alive = 0;
        for (uint16_t u = 0; u < count; u++) {
            if (selected[u] && context->process[u] != 0) {
                alive = 1;
                break;
            }
        }
        if (!alive) return;
        sys_sleep(10);
    }

    any = 0;
    for (uint16_t u = 0; u < count; u++) {
        if (!selected[u] || context->process[u] == 0) continue;
        (void)sys_rpc(context->process[u], PROCESS_RPC_TERMINATE,
                      INIT_RESULT_SIGNAL, 0);
        any = 1;
    }
    if (any) {
        sys_sleep(50);
        initd_capability_poll_processes(context, supervisor, initd_now_ms());
    }
}

void initd_capability_execute_power_action(InitCapabilityBackend* context,
                                           InitSupervisor* supervisor) {
    if (!context || !supervisor || context->power_action == 0) return;

    const InitManifest* manifest = supervisor->manifest;
    uint16_t count = manifest->unit_count;
    for (uint16_t u = 0; u < count; u++) {
        supervisor->units[u].desired_active = 0;
    }
    supervisor->transaction_active = 0;

    if (context->power_action == 2) {
        initd_log_info("initd: rebooting system");
    } else if (context->power_action == 3) {
        initd_log_info("initd: halting system");
    } else {
        initd_log_info("initd: shutting down system (poweroff)");
    }

    int nevfs_unit = -1;
    uint8_t leaf_mask[INITD_MAX_UNITS] = { 0 };
    uint8_t mid_mask[INITD_MAX_UNITS] = { 0 };
    uint8_t fs_mask[INITD_MAX_UNITS] = { 0 };
    for (uint16_t u = 0; u < count; u++) {
        if (initd_unit_name_is(manifest, u, "nevfsfs.service")
            || initd_unit_executable_is(manifest, u, "fsd")) {
            if (nevfs_unit < 0 || initd_unit_name_is(manifest, u, "nevfsfs.service")) {
                nevfs_unit = (int)u;
            }
            fs_mask[u] = 1;
        } else if (is_infra_service(manifest, u)) {
            mid_mask[u] = 1;
        } else {
            leaf_mask[u] = 1;
        }
    }

    if (!context->power_force) {
        stop_unit_group(context, supervisor, leaf_mask, 2000U);
        stop_unit_group(context, supervisor, mid_mask, 1500U);
    }

    if (nevfs_unit >= 0 && context->activation_remote[nevfs_unit] != NEVA_INVALID_HANDLE) {
        uint64_t sync_budget_ms = context->power_force ? 500U : 2000U;
        uint64_t sync_deadline = (sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0)
            + sync_budget_ms) * 1000000ULL;
        (void)sys_service_call(
            context->activation_remote[nevfs_unit],
            MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT, 0, 0, 0, 0, sync_deadline);
        (void)sys_service_call(
            context->activation_remote[nevfs_unit],
            MOUNT_PROVIDER_RPC_FLUSH, 0, 0, 0, 0, sync_deadline);
        initd_log_ok("initd: filesystem synced");
    }

    if (!context->power_force) {
        stop_unit_group(context, supervisor, fs_mask, 1000U);
    }

    if (context->power_action == 2) {
        initd_log_ok("initd: system reboot");
    } else if (context->power_action == 3) {
        initd_log_ok("initd: system halt");
    } else {
        initd_log_ok("initd: system poweroff");
    }
    sys_sleep(50);

    uint32_t rpc = context->power_action == 2
        ? SYSTEM_RPC_REBOOT : SYSTEM_RPC_POWEROFF;
    (void)sys_rpc(context->system, rpc, 0, 0);

    initd_log_err("initd: power action unsupported");
    context->power_action = 0;
    context->power_force = 0;
}
