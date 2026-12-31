#include "initd_app_internal.h"

static size_t audit_append_str(char* buf, size_t cap, size_t pos,
                               const char* s) {
    if (!s) return pos;
    for (size_t i = 0; s[i] && pos + 1U < cap; i++) {
        buf[pos++] = s[i];
    }
    buf[pos] = '\0';
    return pos;
}

static size_t audit_append_u64(char* buf, size_t cap, size_t pos,
                               uint64_t val) {
    char tmp[24];
    size_t n = 0;
    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0 && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (val % 10ULL));
            val /= 10ULL;
        }
    }
    while (n > 0 && pos + 1U < cap) {
        buf[pos++] = tmp[--n];
    }
    buf[pos] = '\0';
    return pos;
}

static void initd_audit_power(InitCapabilityBackend* context, int warn,
                              uint32_t pid, uint32_t uid, const char* action,
                              int force, const char* status) {
    uint64_t ts_ms = (context && context->system)
        ? sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0) : 0ULL;
    char line[224];
    size_t pos = 0;
    line[0] = '\0';
    pos = audit_append_str(line, sizeof(line), pos, "AUDIT: ts_ms=");
    pos = audit_append_u64(line, sizeof(line), pos, ts_ms);
    pos = audit_append_str(line, sizeof(line), pos, " svc=initd event=power");
    pos = audit_append_str(line, sizeof(line), pos, " pid=");
    pos = audit_append_u64(line, sizeof(line), pos, pid);
    pos = audit_append_str(line, sizeof(line), pos, " uid=");
    pos = audit_append_u64(line, sizeof(line), pos, uid);
    pos = audit_append_str(line, sizeof(line), pos, " action=");
    pos = audit_append_str(line, sizeof(line), pos, action);
    pos = audit_append_str(line, sizeof(line), pos, " force=");
    pos = audit_append_u64(line, sizeof(line), pos, force ? 1ULL : 0ULL);
    pos = audit_append_str(line, sizeof(line), pos, " status=");
    pos = audit_append_str(line, sizeof(line), pos, status);
    if (warn) initd_log_warn(line);
    else initd_log_info(line);
}

static void initd_audit_admin(InitCapabilityBackend* context, int warn,
                              uint32_t pid, uint32_t uid, const char* action,
                              const char* target, const char* status) {
    uint64_t ts_ms = (context && context->system)
        ? sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0) : 0ULL;
    char line[224];
    size_t pos = 0;
    line[0] = '\0';
    pos = audit_append_str(line, sizeof(line), pos, "AUDIT: ts_ms=");
    pos = audit_append_u64(line, sizeof(line), pos, ts_ms);
    pos = audit_append_str(line, sizeof(line), pos, " svc=initd event=");
    pos = audit_append_str(line, sizeof(line), pos, action);
    pos = audit_append_str(line, sizeof(line), pos, " pid=");
    pos = audit_append_u64(line, sizeof(line), pos, pid);
    pos = audit_append_str(line, sizeof(line), pos, " uid=");
    pos = audit_append_u64(line, sizeof(line), pos, uid);
    pos = audit_append_str(line, sizeof(line), pos, " target=");
    pos = audit_append_str(line, sizeof(line), pos,
                           (target && target[0]) ? target : "-");
    pos = audit_append_str(line, sizeof(line), pos, " status=");
    pos = audit_append_str(line, sizeof(line), pos, status);
    if (warn) initd_log_warn(line);
    else initd_log_info(line);
}

static void flush_fs_unit(InitCapabilityBackend* context,
                          const InitManifest* manifest, uint16_t unit,
                          uint64_t budget_ms) {
    if (!context || !manifest || unit >= manifest->unit_count
        || context->fs_flushed[unit]
        || context->activation_remote[unit] == NEVA_INVALID_HANDLE
        || !initd_unit_executable_is(manifest, unit, "fsd")) {
        return;
    }
    uint64_t sync_deadline = (sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0)
        + budget_ms) * 1000000ULL;
    (void)sys_service_call(
        context->activation_remote[unit],
        MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT, 0, 0, 0, 0, sync_deadline);
    (void)sys_service_call(
        context->activation_remote[unit],
        MOUNT_PROVIDER_RPC_FLUSH, 0, 0, 0, 0, sync_deadline);
    context->fs_flushed[unit] = 1;
    initd_log_kv(INITD_LOG_OK, "initd: filesystem synced unit=",
                 init_manifest_string(manifest, manifest->units[unit].name));
}

static void flush_all_filesystems(InitCapabilityBackend* context,
                                  const InitManifest* manifest,
                                  uint64_t budget_ms) {
    uint16_t fsd_units[4];
    uint32_t fsd_count = 0;
    for (uint16_t u = 0; u < manifest->unit_count && fsd_count < 4U; u++) {
        if (!context->fs_flushed[u]
            && context->activation_remote[u] != NEVA_INVALID_HANDLE
            && initd_unit_executable_is(manifest, u, "fsd")) {
            fsd_units[fsd_count++] = u;
        }
    }
    if (fsd_count == 0) return;
    if (fsd_count == 1U) {
        flush_fs_unit(context, manifest, fsd_units[0], budget_ms);
    } else {
        uint64_t sync_deadline = (sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0)
            + budget_ms) * 1000000ULL;
        int64_t slots[4] = { -1, -1, -1, -1 };
        for (uint32_t i = 0; i < fsd_count; i++) {
            slots[i] = sys_service_async_call(
                context->activation_remote[fsd_units[i]],
                MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT, 0, 0, 0, 0, sync_deadline);
        }
        for (uint32_t i = 0; i < fsd_count; i++) {
            if (slots[i] >= 0) {
                (void)sys_service_wait((uint64_t)slots[i], sync_deadline);
            }
            slots[i] = sys_service_async_call(
                context->activation_remote[fsd_units[i]],
                MOUNT_PROVIDER_RPC_FLUSH, 0, 0, 0, 0, sync_deadline);
        }
        for (uint32_t i = 0; i < fsd_count; i++) {
            if (slots[i] >= 0) {
                (void)sys_service_wait((uint64_t)slots[i], sync_deadline);
            }
            uint16_t u = fsd_units[i];
            context->fs_flushed[u] = 1;
            initd_log_kv(INITD_LOG_OK, "initd: filesystem synced unit=",
                         init_manifest_string(manifest, manifest->units[u].name));
        }
    }
    initd_log_ok("initd: filesystem synced");
}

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

    // SILT-C04: Skip launching Weston/waylandd on headless configurations where
    // no display or GPU device exists (eliminates 342 ms boot + 62.5 Hz burn).
    if (initd_unit_name_is(manifest, unit, "waylandd.service")
        && !context->logical_display && !context->logical_gpu) {
        initd_log_info("initd: skip unit=waylandd.service (no display device)");
        return INIT_STATUS_SKIPPED;
    }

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
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    memset(spec, 0, sizeof(*spec));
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
        static const size_t service_name_lengths[] = { 4, 5 };
        const int16_t service_units[2] = {
            context->authd_unit, context->tcpipd_unit,
        };
        for (uint32_t service = 0; service < 2; service++) {
            int service_unit = service_units[service];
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
        if (context->admin_remote != NEVA_INVALID_HANDLE
            && initd_append_binding(
                   blob, &binding_count, &name_cursor,
                   context->admin_remote,
                   HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                       | HANDLE_RIGHT_TRANSFER,
                   NEVA_SPAWN_TRANSFER_COPY, "initd.admin", 11)
                   != INIT_STATUS_OK) {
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
        // SC-SEC-01: Grant private non-transferable AUTOLOGIN remote only to
        // sessiond; public auth remote allows ONLY AUTH_LOGIN.
        if (context->auth_autologin_remote != NEVA_INVALID_HANDLE
            && initd_append_binding(
                   blob, &binding_count, &name_cursor,
                   context->auth_autologin_remote,
                   HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                   NEVA_SPAWN_TRANSFER_COPY, "auth.autologin", 14)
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
    uint16_t cap_begin = context->cap_contiguous ? context->cap_start[unit] : 0;
    uint16_t cap_end = context->cap_contiguous
        ? (uint16_t)(context->cap_start[unit] + context->cap_count[unit])
        : manifest->capability_count;
    for (uint16_t index = cap_begin; index < cap_end; index++) {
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
    if (names_length > 0 && final_names != temporary_names) {
        memmove(blob + final_names, blob + temporary_names, names_length);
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
    context->fs_flushed[unit] = 0;
    NevaProcessInfoV1 process_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            context->process[unit], PROCESS_RPC_QUERY,
            (uint64_t)(uintptr_t)&process_info, sizeof(process_info))
            != NEVA_STATUS_OK
        || process_info.process_id == 0) {
        goto spawned_fail;
    }
    context->process_pid[unit] = process_info.process_id;
    // Acquire exit event for event-driven supervision (PERF-02).
    int64_t exit_ev = (int64_t)sys_rpc(
        context->process[unit], PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    if (exit_ev > 0 && exit_ev <= UINT32_MAX) {
        context->exit_event[unit] = (uint32_t)exit_ev;
    }
    // Retain context->domain[unit] while active so forced stops can terminate
    // all processes in the unit's domain (SC-SEC-14).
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
    context->domain[unit] = 0;
    context->exit_event[unit] = 0;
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
    if (context->shutting_down && !context->fs_flushed[unit]) {
        flush_fs_unit(context, &g_manifest, unit, 2000U);
    }
    uint32_t method = force ? PROCESS_RPC_TERMINATE : PROCESS_RPC_SIGNAL;
    uint64_t argument = force ? INIT_RESULT_SIGNAL : SIGTERM;
    NevaStatus st = (NevaStatus)(int64_t)sys_rpc(
        context->process[unit], method, argument, 0);
    if (force && context->domain[unit] != 0) {
        (void)sys_rpc(context->domain[unit], SERVICE_DOMAIN_RPC_TERMINATE,
                      0, 0);
    }
    return st == NEVA_STATUS_OK ? INIT_STATUS_OK : INIT_STATUS_BACKEND;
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

    // Pass both console and system (read+rpc+admin) so rescue shell can report
    // diagnostics (uptime, mem, ps) and perform reboot/halt (GAP-05).
    _Alignas(8) uint8_t blob[sizeof(NevaSpawnSpecV1)
                             + 2U * sizeof(NevaSpawnHandleV1) + 13U] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint32_t name_offset = sizeof(*spec) + 2U * sizeof(NevaSpawnHandleV1);
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .total_size = sizeof(blob),
        .executable_handle = (uint32_t)executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .bindings_offset = sizeof(*spec),
        .binding_count = 2,
        .names_offset = name_offset,
        .names_length = 13,
        .unit_id = UINT32_MAX,
        .instance_generation = 1,
    };
    NevaSpawnHandleV1 entries[2] = {
        {
            .source_handle = context->console,
            .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                | HANDLE_RIGHT_RPC,
            .transfer = NEVA_SPAWN_TRANSFER_COPY,
            .name_length = 7,
            .name_offset = name_offset,
        },
        {
            .source_handle = context->system,
            .requested_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_ADMIN,
            .transfer = NEVA_SPAWN_TRANSFER_COPY,
            .name_length = 6,
            .name_offset = name_offset + 7U,
        },
    };
    memcpy(blob + spec->bindings_offset, entries, sizeof(entries));
    memcpy(blob + name_offset, "console", 7);
    memcpy(blob + name_offset + 7U, "system", 6);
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
    } else if (action == INIT_CRITICAL_REBOOT) {
        initd_log_warn("CRITICAL_ACTION: REBOOT");
        if (context->power_action == 0) {
            context->power_action = 2;
            context->power_force = 0;
        }
    } else if (action == INIT_CRITICAL_HALT) {
        initd_log_warn("CRITICAL_ACTION: HALT");
        if (context->power_action == 0) {
            context->power_action = 3;
            context->power_force = 0;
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

static uint64_t next_supervisor_deadline_ms(const InitSupervisor* supervisor) {
    uint64_t earliest = UINT64_MAX;
    for (uint16_t u = 0; u < supervisor->manifest->unit_count; u++) {
        const InitUnitRuntime* rt = &supervisor->units[u];
        const InitUnit* def = &supervisor->manifest->units[u];
        if (rt->state == INIT_STATE_BACKOFF && rt->restart_at_ms < earliest) {
            earliest = rt->restart_at_ms;
        }
        if ((rt->state == INIT_STATE_STARTING
             || rt->state == INIT_STATE_STOPPING
             || (rt->state == INIT_STATE_READY && def->watchdog_ms != 0))
            && rt->deadline_ms != 0 && rt->deadline_ms < earliest) {
            earliest = rt->deadline_ms;
        }
        if (rt->state == INIT_STATE_READY && rt->backoff_ms != 0
            && def->stable_ready_ms != 0) {
            uint64_t stable_at = rt->ready_since_ms + def->stable_ready_ms;
            if (stable_at < earliest) earliest = stable_at;
        }
    }
    return earliest;
}

// Event-driven wait on control port + active unit exit events + next timer
// deadline, optionally bounded by max_deadline_ms (SILT-H40).
void initd_capability_wait_until(InitCapabilityBackend* context,
                                 InitSupervisor* supervisor,
                                 uint64_t max_deadline_ms,
                                 uint64_t fallback_ms) {
    if (!context || !supervisor) return;
    // Clear binary control_event BEFORE querying queued_calls so any arrival
    // during or after the query re-arms the event without missed wakeups.
    if (context->control_event) {
        (void)sys_event_wait(context->control_event, 0, EVENT_WAIT_NONBLOCK);
    }
    if (context->control_port) {
        NevaServicePortInfoV1 pinfo = { 0 };
        if ((NevaStatus)(int64_t)sys_rpc(
                context->control_port, SERVICE_PORT_RPC_QUERY,
                (uint64_t)(uintptr_t)&pinfo, sizeof(pinfo)) == NEVA_STATUS_OK
            && pinfo.queued_calls > 0) {
            return;
        }
    }

    uint32_t events[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t count = 0;
    int overflow = 0;
    if (context->control_event) {
        events[count++] = context->control_event;
    }
    for (uint16_t u = 0; u < supervisor->manifest->unit_count; u++) {
        if (!context->process[u]) continue;
        if (!context->exit_event[u] || count >= NEVA_EVENT_WAIT_ANY_MAX) {
            overflow = 1;
            continue;
        }
        events[count++] = context->exit_event[u];
    }

    uint64_t now_ms = sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0);
    uint64_t next_ms = next_supervisor_deadline_ms(supervisor);
    if (max_deadline_ms < next_ms) next_ms = max_deadline_ms;
    uint64_t deadline_ns = NEVA_DEADLINE_INFINITE;
    if (next_ms != UINT64_MAX) {
        if (next_ms <= now_ms) return;
        deadline_ns = next_ms * 1000000ULL;
    }
    if (overflow || count == 0) {
        uint64_t cap_ns = (now_ms + fallback_ms) * 1000000ULL;
        if (deadline_ns == NEVA_DEADLINE_INFINITE || cap_ns < deadline_ns) {
            deadline_ns = cap_ns;
        }
    }
    if (count == 0) {
        uint64_t wait_ms = fallback_ms;
        if (next_ms != UINT64_MAX && next_ms - now_ms < wait_ms) {
            wait_ms = next_ms - now_ms;
        }
        if (wait_ms > 0) sys_sleep((uint32_t)wait_ms);
        return;
    }
    (void)sys_event_wait_any(events, count, deadline_ns, 0);
}

void initd_capability_wait_runtime(InitCapabilityBackend* context,
                                   InitSupervisor* supervisor,
                                   uint64_t fallback_ms) {
    initd_capability_wait_until(context, supervisor, UINT64_MAX, fallback_ms);
}

static int handle_one_control(InitCapabilityBackend* context,
                              InitSupervisor* supervisor,
                              uint64_t now_ms, uint64_t deadline_ns) {
    uint32_t binding = context->control_binding;
    NevaArchSyscallRet13 raw_ret;
    for (;;) {
        neva_arch_syscall_ret13(SYS_SERVICE_RECV, binding, deadline_ns, &raw_ret);
        if ((NevaStatus)(int64_t)raw_ret.r[0] == NEVA_STATUS_OK
            && raw_ret.r[1] == 0) {
            continue;
        }
        break;
    }
    NevaServiceInvocation invocation = sys_service_decode_invocation(&raw_ret);
    if (invocation.status != NEVA_STATUS_OK) return 0;
    uint32_t caller_tgid = neva_service_meta_caller_tgid(
        raw_ret.r[12], invocation.caller_pid);
    if (invocation.handle) (void)sys_handle_close(invocation.handle);
    if (invocation.second_handle) {
        (void)sys_handle_close(invocation.second_handle);
    }

    if (invocation.method == INITD_CONTROL_POWEROFF
        || invocation.method == INITD_CONTROL_REBOOT
        || invocation.method == INITD_CONTROL_HALT) {
        const char* action_name = invocation.method == INITD_CONTROL_REBOOT
            ? "reboot" : (invocation.method == INITD_CONTROL_HALT
                          ? "halt" : "poweroff");
        int force = (invocation.arg0 & INITD_POWER_FLAG_FORCE) != 0U;
        int64_t reply_status;
        // SC-SEC-04: Restrict poweroff/reboot/halt strictly to root (euid == 0).
        if (invocation.caller_euid != 0U) {
            reply_status = NEVA_STATUS_ACCESS_DENIED;
            initd_audit_power(context, 1, invocation.caller_pid,
                              invocation.caller_euid, action_name, force,
                              "deny");
        } else if (context->power_action != 0) {
            reply_status = INIT_STATUS_BUSY;
            initd_audit_power(context, 1, invocation.caller_pid,
                              invocation.caller_euid, action_name, force,
                              "busy");
        } else {
            context->power_action = (uint8_t)(
                invocation.method == INITD_CONTROL_REBOOT ? 2U
                : (invocation.method == INITD_CONTROL_HALT ? 3U : 1U));
            context->power_force = (uint8_t)force;
            reply_status = NEVA_STATUS_OK;
            initd_audit_power(context, 0, invocation.caller_pid,
                              invocation.caller_euid, action_name, force, "ok");
        }
        (void)sys_service_reply(binding, invocation.invocation,
                                (uint64_t)reply_status, 0);
        return 1;
    }

    if (invocation.method == INITD_CONTROL_UNIT_STATUS
        || invocation.method == INITD_CONTROL_UNIT_START
        || invocation.method == INITD_CONTROL_UNIT_STOP
        || invocation.method == INITD_CONTROL_UNIT_RESTART) {
        const char* action_name =
            invocation.method == INITD_CONTROL_UNIT_START ? "unit_start"
            : invocation.method == INITD_CONTROL_UNIT_STOP ? "unit_stop"
            : invocation.method == INITD_CONTROL_UNIT_RESTART ? "unit_restart"
            : "unit_status";
        // GAP-03: Runtime unit control RPCs require root (euid == 0).
        if (invocation.caller_euid != 0U) {
            initd_audit_admin(context, 1, invocation.caller_pid,
                              invocation.caller_euid, action_name, "-", "deny");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return 1;
        }
        char unit_name[INITD_MAX_NAME + 1U];
        if (invocation.payload_length < 2U
            || invocation.payload_length > sizeof(unit_name)) {
            initd_audit_admin(context, 1, invocation.caller_pid,
                              invocation.caller_euid, action_name, "-",
                              "invalid");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return 1;
        }
        memcpy(unit_name, (const char*)(uintptr_t)invocation.arg0,
               invocation.payload_length);
        if (unit_name[invocation.payload_length - 1U] != '\0') {
            initd_audit_admin(context, 1, invocation.caller_pid,
                              invocation.caller_euid, action_name, "-",
                              "invalid");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return 1;
        }
        int unit = init_manifest_find_unit(supervisor->manifest, unit_name);
        if (unit < 0) {
            initd_audit_admin(context, 1, invocation.caller_pid,
                              invocation.caller_euid, action_name, unit_name,
                              "not_found");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return 1;
        }
        if (invocation.method == INITD_CONTROL_UNIT_STATUS) {
            const InitUnitRuntime* rt = &supervisor->units[unit];
            uint64_t packed = ((uint64_t)(context->process_pid[unit]
                                          & 0x7FFFFFFFU) << 32)
                | ((uint64_t)(rt->generation & 0xFFFFU) << 16)
                | ((uint64_t)(rt->result & 0xFFU) << 8)
                | (uint64_t)(rt->state & 0xFFU);
            (void)sys_service_reply(binding, invocation.invocation, packed, 0);
            return 1;
        }
        InitStatus st;
        if (invocation.method == INITD_CONTROL_UNIT_START) {
            st = init_supervisor_start_unit(supervisor, (uint16_t)unit, now_ms);
        } else if (invocation.method == INITD_CONTROL_UNIT_STOP) {
            int force = (invocation.arg1 & INITD_POWER_FLAG_FORCE) != 0U;
            st = init_supervisor_stop_unit(
                supervisor, (uint16_t)unit, force, now_ms);
        } else {
            st = init_supervisor_restart_unit(
                supervisor, (uint16_t)unit, now_ms);
        }
        int64_t reply_code = st == INIT_STATUS_OK ? NEVA_STATUS_OK
            : st == INIT_STATUS_BUSY ? NEVA_STATUS_BUSY
            : NEVA_STATUS_INVALID_ARGUMENT;
        initd_audit_admin(context, st != INIT_STATUS_OK,
                          invocation.caller_pid, invocation.caller_euid,
                          action_name, unit_name,
                          st == INIT_STATUS_OK ? "ok" : "err");
        (void)sys_service_reply(binding, invocation.invocation,
                                (uint64_t)reply_code, 0);
        return 1;
    }

    InitStatus status = INIT_STATUS_STALE;
    if (invocation.arg0 > 0
        && invocation.arg0 <= supervisor->manifest->unit_count) {
        uint16_t unit = (uint16_t)invocation.arg0 - 1U;
        uint32_t expected_pid = context->process_pid[unit];
        if (expected_pid != 0U
            && (expected_pid == caller_tgid
                || expected_pid == invocation.caller_pid)) {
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
    return 1;
}

void initd_capability_poll_controls_timeout(InitCapabilityBackend* context,
                                            InitSupervisor* supervisor,
                                            uint64_t now_ms,
                                            uint64_t timeout_ms) {
    if (!context || !supervisor || !context->control_binding) return;
    uint32_t drained = 0;
    if (timeout_ms > 0) {
        uint64_t dl = (now_ms + timeout_ms) * 1000000ULL;
        if (!handle_one_control(context, supervisor, now_ms, dl)) return;
        drained = 1U;
    }
    while (drained < 16U) {
        uint32_t queued = 1U;
        if (context->control_port) {
            NevaServicePortInfoV1 pinfo = { 0 };
            if ((NevaStatus)(int64_t)sys_rpc(
                    context->control_port, SERVICE_PORT_RPC_QUERY,
                    (uint64_t)(uintptr_t)&pinfo, sizeof(pinfo))
                    != NEVA_STATUS_OK
                || pinfo.queued_calls == 0) {
                return;
            }
            queued = pinfo.queued_calls;
            if (queued > 16U - drained) queued = 16U - drained;
        }
        uint64_t dl = (now_ms + 1U) * 1000000ULL;
        for (uint32_t i = 0; i < queued; i++) {
            if (!handle_one_control(context, supervisor, now_ms, dl)) {
                return;
            }
            drained++;
        }
        if (!context->control_port) break;
    }
}

void initd_capability_poll_controls(InitCapabilityBackend* context,
                                    InitSupervisor* supervisor,
                                    uint64_t now_ms) {
    initd_capability_poll_controls_timeout(context, supervisor, now_ms, 0U);
}

void initd_capability_poll_processes(InitCapabilityBackend* context,
                                     InitSupervisor* supervisor,
                                     uint64_t now_ms) {
    if (!context || !supervisor) return;
    // Single-syscall exit-event pre-filter skips O(U) PROCESS_RPC_QUERY
    // storms whenever no supervised process has exited (SILT-H40).
    uint32_t exit_events[NEVA_EVENT_WAIT_ANY_MAX];
    uint32_t exit_count = 0;
    int overflow = 0;
    for (uint16_t unit = 0; unit < supervisor->manifest->unit_count; unit++) {
        if (!context->process[unit]) continue;
        if (!context->exit_event[unit]
            || exit_count >= NEVA_EVENT_WAIT_ANY_MAX) {
            overflow = 1;
            continue;
        }
        exit_events[exit_count++] = context->exit_event[unit];
    }
    if (!overflow) {
        if (exit_count == 0) return;
        if (sys_event_wait_any(exit_events, exit_count, 0,
                               EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK)
            == NEVA_STATUS_WOULD_BLOCK) {
            return;
        }
    }
    for (uint16_t unit = 0; unit < supervisor->manifest->unit_count; unit++) {
        uint32_t process = context->process[unit];
        if (!process) continue;
        if (context->exit_event[unit]
            && sys_event_wait(context->exit_event[unit], 0,
                              EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK)
                   == NEVA_STATUS_WOULD_BLOCK) {
            continue;
        }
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
        // GAP-03: Classify signal deaths (128 + sig, 1..31) as INIT_RESULT_SIGNAL.
        InitUnitResult result = info.exit_status == 0
            ? INIT_RESULT_SUCCESS
            : (info.exit_status > 128 && info.exit_status < 160)
                  ? INIT_RESULT_SIGNAL : INIT_RESULT_EXIT_CODE;
        uint32_t generation = supervisor->units[unit].generation;
        (void)sys_handle_close(process);
        if (context->domain[unit]) {
            (void)sys_handle_close(context->domain[unit]);
        }
        if (context->exit_event[unit]) {
            (void)sys_handle_close(context->exit_event[unit]);
        }
        // sshd.service does not persist a live session across restarts;
        // release its job_control so restarts register a fresh manager port.
        if (context->job_control[unit]
            && initd_unit_name_is(supervisor->manifest, unit, "sshd.service")) {
            (void)sys_handle_close(context->job_control[unit]);
            context->job_control[unit] = 0;
        }
        context->process[unit] = 0;
        context->process_pid[unit] = 0;
        context->domain[unit] = 0;
        context->exit_event[unit] = 0;
        (void)init_supervisor_notify_exit(
            supervisor, unit, generation, result, now_ms);
        initd_log_kv(INITD_LOG_INFO, "initd: exit unit=",
                     init_manifest_string(
                         supervisor->manifest,
                         supervisor->manifest->units[unit].name));
    }
}

void initd_capability_execute_power_action(InitCapabilityBackend* context,
                                           InitSupervisor* supervisor) {
    if (!context || !supervisor || context->power_action == 0) return;

    const InitManifest* manifest = supervisor->manifest;
    for (uint16_t u = 0; u < manifest->unit_count; u++) {
        context->fs_flushed[u] = 0;
    }

    if (context->power_action == 2) {
        initd_log_info("initd: rebooting system");
    } else if (context->power_action == 3) {
        initd_log_info("initd: halting system");
    } else {
        initd_log_info("initd: shutting down system (poweroff)");
    }

    // GAP-03: Drive reverse-topological init_supervisor_shutdown() with
    // multi-filesystem provider flushing instead of hardcoded 3-bucket stops.
    if (!context->power_force) {
        context->shutting_down = 1;
        uint64_t start_ms = sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0);
        uint64_t overall_deadline = start_ms + 10000ULL;
        (void)init_supervisor_shutdown(supervisor, start_ms);
        while (supervisor->shutdown_active) {
            uint64_t now = sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0);
            if (now >= overall_deadline) {
                initd_log_warn("initd: shutdown budget expired; forcing sync");
                break;
            }
            initd_capability_wait_until(context, supervisor, overall_deadline,
                                        50U);
            now = sys_rpc(context->system, SYSTEM_RPC_UPTIME, 0, 0);
            initd_capability_poll_processes(context, supervisor, now);
            (void)init_supervisor_step(supervisor, now);
        }
        context->shutting_down = 0;
    }

    flush_all_filesystems(context, manifest,
                          context->power_force ? 500U : 2000U);

    if (context->power_action == 2) {
        initd_log_ok("initd: system reboot");
    } else if (context->power_action == 3) {
        initd_log_ok("initd: system halt");
    } else {
        initd_log_ok("initd: system poweroff");
    }
    sys_sleep(10);

    uint32_t rpc = context->power_action == 2
        ? SYSTEM_RPC_REBOOT : SYSTEM_RPC_POWEROFF;
    (void)sys_rpc(context->system, rpc, 0, 0);

    initd_log_err("initd: power action unsupported");
    context->power_action = 0;
    context->power_force = 0;
}
