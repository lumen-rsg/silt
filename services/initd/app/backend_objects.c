#include "initd_app_internal.h"

int initd_unit_executable_is(const InitManifest* manifest, uint16_t unit,
                             const char* expected) {
    return unit < manifest->unit_count
        && manifest->units[unit].kind == INIT_UNIT_SERVICE
        && init_manifest_string_equals(
               manifest, manifest->units[unit].executable, expected);
}

int initd_unit_name_is(const InitManifest* manifest, uint16_t unit,
                       const char* expected) {
    return unit < manifest->unit_count
        && init_manifest_string_equals(
               manifest, manifest->units[unit].name, expected);
}

uint32_t initd_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

uint32_t initd_create_domain(uint32_t factory, uint32_t flags,
                             uint32_t max_processes) {
    NevaDomainLimitsV1 limits = {
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(limits),
        .flags = flags,
        .max_processes = max_processes,
        // Slot zero is invalid; the process table exposes 511 usable tokens.
        // Driver domains need room for one typed resource set per device.
        .max_handles = 511,
        .max_reserved_pages = VM_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_LIMIT_PINNED_PAGES,
    };
    int64_t result = sys_factory_create_domain(factory, &limits);
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static uint32_t create_port(uint32_t factory, uint64_t interface_id,
                            uint32_t flags, uint16_t queue_limit,
                            uint16_t inflight_limit) {
    uint32_t activation_event = NEVA_INVALID_HANDLE;
    if ((flags & NEVA_SERVICE_PORT_FLAG_ACTIVATABLE) != 0) {
        int64_t event = sys_event_create(0, 1);
        if (event <= 0 || event > UINT32_MAX) return NEVA_INVALID_HANDLE;
        activation_event = (uint32_t)event;
    }
    NevaServicePortCreateV1 create = {
        .magic = NEVA_SERVICE_PORT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .flags = flags,
        .activation_event_handle = activation_event,
        .queue_limit = queue_limit,
        .inflight_limit = inflight_limit,
        .interface_id = interface_id,
    };
    int64_t result = (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    if (activation_event != NEVA_INVALID_HANDLE) {
        (void)sys_handle_close(activation_event);
    }
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static uint32_t mint_remote(uint32_t port, uint64_t interface_id,
                            uint32_t methods, uint32_t flags) {
    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .flags = flags,
        .interface_id = interface_id,
    };
    int64_t result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

uint32_t initd_mint_remote_v2(uint32_t port, uint32_t object_type,
                              uint64_t interface_id, uint64_t object_id,
                              uint32_t methods, uint32_t flags) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .flags = flags,
        .object_type = object_type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t result = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result
                                              : NEVA_INVALID_HANDLE;
}

static InitStatus prepare_control(InitCapabilityBackend* context) {
    uint64_t interface_id = INITD_CONTROL_INTERFACE;
    context->control_port = create_port(
        context->factory, interface_id, 0, NEVA_SERVICE_QUEUE_MAX, 16);
    context->control_remote = mint_remote(
        context->control_port, interface_id,
        (1U << (INITD_CONTROL_READY - 1U))
            | (1U << (INITD_CONTROL_WATCHDOG - 1U)),
        NEVA_REMOTE_FLAG_ALLOW_ASYNC);
    context->power_remote = mint_remote(
        context->control_port, interface_id,
        (1U << (INITD_CONTROL_POWEROFF - 1U))
            | (1U << (INITD_CONTROL_REBOOT - 1U))
            | (1U << (INITD_CONTROL_HALT - 1U)), 0);
    context->admin_remote = mint_remote(
        context->control_port, interface_id,
        (1U << (INITD_CONTROL_POWEROFF - 1U))
            | (1U << (INITD_CONTROL_REBOOT - 1U))
            | (1U << (INITD_CONTROL_HALT - 1U))
            | (1U << (INITD_CONTROL_UNIT_STATUS - 1U))
            | (1U << (INITD_CONTROL_UNIT_START - 1U))
            | (1U << (INITD_CONTROL_UNIT_STOP - 1U))
            | (1U << (INITD_CONTROL_UNIT_RESTART - 1U)), 0);
    if (!context->control_port || !context->control_remote
        || !context->power_remote || !context->admin_remote) {
        return INIT_STATUS_BACKEND;
    }

    // Binary event (max_count = 1) prevents token accumulation when multiple
    // control RPCs arrive between waits (SILT-H40).
    int64_t ctrl_ev = sys_event_create(0, 1);
    if (ctrl_ev <= 0 || ctrl_ev > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->control_event = (uint32_t)ctrl_ev;

    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = 1,
        .domain_handle = context->init_domain,
        .receive_event_handle = context->control_event,
    };
    int64_t binding = (int64_t)sys_rpc(
        context->control_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (binding <= 0 || binding > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->control_binding = (uint32_t)binding;
    return INIT_STATUS_OK;
}

static InitStatus acquire_logical_devices(InitCapabilityBackend* context) {
    NevaDeviceManagerInfoV1 info = {0};
    NevaServiceResult q_res = sys_service_call(
        context->devmgr, DEVMGR_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE);
    if (q_res.status != NEVA_STATUS_OK
        || info.magic != NEVA_DEVMGR_INFO_MAGIC) {
        return INIT_STATUS_BACKEND;
    }
    if (info.device_count == 0) return INIT_STATUS_OK;

    struct {
        NevaDeviceManagerListV1 header;
        NevaLogicalDeviceEntryV1 entries[NEVA_LOGICAL_DEVICE_MAX];
    } listing = {
        .header = {
            .magic = NEVA_DEVMGR_LIST_MAGIC,
            .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceManagerListV1),
            .expected_generation = info.generation,
            .filter_class = NEVA_DEVICE_OTHER,
            .entry_capacity = NEVA_LOGICAL_DEVICE_MAX,
        },
    };
    NevaServiceResult l_res = sys_service_call(
        context->devmgr, DEVMGR_RPC_LIST,
        (uint64_t)(uintptr_t)&listing, 0, 0, sizeof(listing),
        NEVA_DEADLINE_INFINITE);
    if (l_res.status != NEVA_STATUS_OK) return INIT_STATUS_BACKEND;

    enum { DEV_WANT_NET = 1, DEV_WANT_BLK, DEV_WANT_DISP,
           DEV_WANT_GPU, DEV_WANT_AUDIO, DEV_WANT_INP };
    typedef struct {
        uint8_t kind;
        uint8_t sub_idx;
        NevaDeviceManagerOpenV1 req;
    } PendingDevOpen;
    PendingDevOpen wanted[12];
    uint32_t want_count = 0;
    int has_net = 0, has_disp = 0, has_gpu = 0, has_audio = 0;
    uint32_t blk_cnt = 0, inp_cnt = 0;
    for (uint16_t i = 0; i < listing.header.entry_count && want_count < 12U; i++) {
        const NevaLogicalDeviceEntryV1* entry = &listing.entries[i];
        uint8_t kind = 0;
        uint8_t sub = 0;
        if (entry->device_class == NEVA_DEVICE_NETWORK && !has_net) {
            kind = DEV_WANT_NET;
            has_net = 1;
        } else if (entry->device_class == NEVA_DEVICE_BLOCK && blk_cnt < 4U) {
            kind = DEV_WANT_BLK;
            sub = (uint8_t)(blk_cnt++);
        } else if (entry->device_class == NEVA_DEVICE_DISPLAY && !has_disp) {
            kind = DEV_WANT_DISP;
            has_disp = 1;
        } else if (entry->device_class == NEVA_DEVICE_GPU && !has_gpu) {
            kind = DEV_WANT_GPU;
            has_gpu = 1;
        } else if (entry->device_class == NEVA_DEVICE_AUDIO && !has_audio) {
            kind = DEV_WANT_AUDIO;
            has_audio = 1;
        } else if (entry->device_class == NEVA_DEVICE_INPUT && inp_cnt < 4U) {
            kind = DEV_WANT_INP;
            sub = (uint8_t)(inp_cnt++);
        } else {
            continue;
        }
        wanted[want_count].kind = kind;
        wanted[want_count].sub_idx = sub;
        wanted[want_count].req = (NevaDeviceManagerOpenV1){
            .magic = NEVA_DEVMGR_OPEN_MAGIC,
            .version = NEVA_LOGICAL_DEVICE_ABI_VERSION,
            .size = sizeof(NevaDeviceManagerOpenV1),
            .expected_logical_id = entry->logical_id,
            .expected_generation = info.generation,
            .requested_rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER,
        };
        want_count++;
    }

    // Pipeline DEVMGR_RPC_OPEN up to 4-deep when devmgr allows async calls,
    // falling back cleanly to synchronous calls otherwise (PERF-SILT-18).
    int async_ok = 1;
    uint32_t cursor = 0;
    while (cursor < want_count) {
        uint32_t batch = want_count - cursor;
        if (batch > 4U) batch = 4U;
        if (!async_ok || batch == 1U) {
            NevaServiceResult opened = sys_service_call(
                context->devmgr, DEVMGR_RPC_OPEN,
                (uint64_t)(uintptr_t)&wanted[cursor].req, 0, 0,
                sizeof(NevaDeviceManagerOpenV1), NEVA_DEADLINE_INFINITE);
            if (opened.status != NEVA_STATUS_OK || !opened.handle) {
                return INIT_STATUS_BACKEND;
            }
            PendingDevOpen* w = &wanted[cursor];
            if (w->kind == DEV_WANT_NET) context->logical_net = opened.handle;
            else if (w->kind == DEV_WANT_BLK) {
                context->logical_block[w->sub_idx] = opened.handle;
                context->logical_block_count++;
            } else if (w->kind == DEV_WANT_DISP) context->logical_display = opened.handle;
            else if (w->kind == DEV_WANT_GPU) context->logical_gpu = opened.handle;
            else if (w->kind == DEV_WANT_AUDIO) context->logical_audio = opened.handle;
            else {
                context->logical_input[w->sub_idx] = opened.handle;
                context->logical_input_count++;
            }
            cursor++;
            continue;
        }
        int64_t slots[4] = { -1, -1, -1, -1 };
        uint32_t issued = 0;
        for (; issued < batch; issued++) {
            int64_t slot = sys_service_async_call(
                context->devmgr, DEVMGR_RPC_OPEN,
                (uint64_t)(uintptr_t)&wanted[cursor + issued].req, 0, 0,
                sizeof(NevaDeviceManagerOpenV1), NEVA_DEADLINE_INFINITE);
            if (slot < 0) {
                if (slot == NEVA_STATUS_ACCESS_DENIED) async_ok = 0;
                break;
            }
            slots[issued] = slot;
        }
        if (issued == 0) {
            async_ok = 0;
            continue;
        }
        for (uint32_t j = 0; j < issued; j++) {
            NevaServiceResult opened = sys_service_wait(
                (uint64_t)slots[j], NEVA_DEADLINE_INFINITE);
            if (opened.status != NEVA_STATUS_OK || !opened.handle) {
                for (uint32_t k = j + 1U; k < issued; k++) {
                    NevaServiceResult drain = sys_service_wait(
                        (uint64_t)slots[k], NEVA_DEADLINE_INFINITE);
                    if (drain.handle) (void)sys_handle_close(drain.handle);
                }
                return INIT_STATUS_BACKEND;
            }
            PendingDevOpen* w = &wanted[cursor + j];
            if (w->kind == DEV_WANT_NET) context->logical_net = opened.handle;
            else if (w->kind == DEV_WANT_BLK) {
                context->logical_block[w->sub_idx] = opened.handle;
                context->logical_block_count++;
            } else if (w->kind == DEV_WANT_DISP) context->logical_display = opened.handle;
            else if (w->kind == DEV_WANT_GPU) context->logical_gpu = opened.handle;
            else if (w->kind == DEV_WANT_AUDIO) context->logical_audio = opened.handle;
            else {
                context->logical_input[w->sub_idx] = opened.handle;
                context->logical_input_count++;
            }
        }
        cursor += issued;
    }
    return INIT_STATUS_OK;
}

InitStatus initd_capability_backend_init(InitCapabilityBackend* context,
                                         const InitManifest* manifest) {
    if (!context || !manifest) return INIT_STATUS_INVALID_ARGUMENT;
    memset(context, 0, sizeof(*context));
    context->authd_unit = -1;
    context->ttyd_unit = -1;
    context->tcpipd_unit = -1;
    context->vfsd_unit = -1;
    context->fsd_fat32_unit = -1;
    context->fsd_ext4_unit = -1;
    context->fsd_nevfs_unit = -1;
    context->cap_contiguous = 1;
    uint16_t prev_cap_unit = UINT16_MAX;
    for (uint16_t index = 0; index < manifest->capability_count; index++) {
        uint16_t cu = manifest->capabilities[index].unit;
        if (cu >= INITD_MAX_UNITS) continue;
        if (context->cap_count[cu] == 0) {
            context->cap_start[cu] = index;
        } else if (cu != prev_cap_unit) {
            context->cap_contiguous = 0;
        }
        context->cap_count[cu]++;
        prev_cap_unit = cu;
    }
    context->factory = initd_startup_handle(
        "factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    context->bundle = initd_startup_handle(
        "bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    context->console = initd_startup_handle("console", 0);
    context->system = initd_startup_handle("system", 0);
    context->credential = initd_startup_handle("credential", 0);
    context->devmgr = initd_startup_handle(
        "devmgr", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    context->init_domain = initd_startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!context->factory || !context->bundle || !context->console
        || !context->system || !context->credential
        || !context->devmgr || !context->init_domain) {
        return INIT_STATUS_BACKEND;
    }
    if (acquire_logical_devices(context) != INIT_STATUS_OK) {
        return INIT_STATUS_BACKEND;
    }
    int64_t ready = sys_event_create(0, 1);
    if (ready <= 0 || ready > UINT32_MAX) return INIT_STATUS_BACKEND;
    context->boot_ready = (uint32_t)ready;
    int credential_required = 0;
    for (uint16_t index = 0; index < manifest->capability_count; index++) {
        if (init_manifest_string_equals(
                manifest, manifest->capabilities[index].provider,
                "bootstrap.credential")) {
            credential_required = 1;
            break;
        }
    }
    if (!credential_required) {
        (void)sys_handle_close(context->credential);
        context->credential = 0;
    }
    context->virtual_cookie = 0x80000000U;
    for (uint32_t view = 0; view < 3; view++) {
        uint64_t interface_id = NEVA_NAMED_INTERFACE_ID + view + 1U;
        context->catalog_port[view] = create_port(
            context->factory, interface_id,
            NEVA_SERVICE_PORT_FLAG_ACTIVATABLE, 8, 8);
        uint32_t methods = neva_named_method_mask(NAMED_RPC_LOOKUP)
            | neva_named_method_mask(3U)
            | neva_named_method_mask(4U);
        if (view == NEVA_NAMED_VIEW_ADMIN - 1U) {
            methods |= neva_named_method_mask(NAMED_RPC_COUNT);
        }
        context->catalog_remote[view] = mint_remote(
            context->catalog_port[view], interface_id, methods, 0);
        if (!context->catalog_port[view] || !context->catalog_remote[view]) {
            return INIT_STATUS_BACKEND;
        }
    }
    if (sys_ns_register("named",
                        context->catalog_remote[NEVA_NAMED_VIEW_PUBLIC - 1U],
                        HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC) < 0) {
        return INIT_STATUS_BACKEND;
    }
#if !NEVA_SILT_MINIMAL
    uint32_t bootstrap_catalog = sys_ns_lookup("named");
    int64_t path_spawn = (int64_t)sys_spawn("rescue");
    int64_t console_spawn = (int64_t)sys_spawn_with_console(
        "rescue", context->console, NULL, 0);
    if (!bootstrap_catalog || sys_ns_lookup("vfs") != NEVA_INVALID_HANDLE
        || sys_ns_lookup("console") != NEVA_INVALID_HANDLE
        || path_spawn != NEVA_STATUS_NOT_SUPPORTED
        || console_spawn != NEVA_STATUS_NOT_SUPPORTED) {
        if (bootstrap_catalog) (void)sys_handle_close(bootstrap_catalog);
        return INIT_STATUS_BACKEND;
    }
    (void)sys_handle_close(bootstrap_catalog);
    initd_log_ok("COMPATIBILITY_REMOVAL: fixed catalog/no path spawn PASS");
#endif
    (void)sys_handle_close(
        context->catalog_remote[NEVA_NAMED_VIEW_PUBLIC - 1U]);
    context->catalog_remote[NEVA_NAMED_VIEW_PUBLIC - 1U] = 0;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        int is_authd = initd_unit_executable_is(manifest, unit, "authd");
        int is_tcpipd = initd_unit_executable_is(manifest, unit, "tcpipd");
        int is_fsd = initd_unit_executable_is(manifest, unit, "fsd");
        int is_vfsd = initd_unit_executable_is(manifest, unit, "vfsd");
        int is_ttyd = initd_unit_executable_is(manifest, unit, "ttyd");
        if (is_authd && context->authd_unit < 0) context->authd_unit = (int16_t)unit;
        if (is_ttyd && context->ttyd_unit < 0) context->ttyd_unit = (int16_t)unit;
        if (is_tcpipd && context->tcpipd_unit < 0) context->tcpipd_unit = (int16_t)unit;
        if (initd_unit_name_is(manifest, unit, "vfsd.service")) {
            context->vfsd_unit = (int16_t)unit;
        } else if (initd_unit_name_is(manifest, unit, "fat32fs.service")) {
            context->fsd_fat32_unit = (int16_t)unit;
        } else if (initd_unit_name_is(manifest, unit, "ext4fs.service")) {
            context->fsd_ext4_unit = (int16_t)unit;
        } else if (initd_unit_name_is(manifest, unit, "nevfsfs.service")) {
            context->fsd_nevfs_unit = (int16_t)unit;
        }
        if (is_authd || is_tcpipd || is_fsd || is_vfsd || is_ttyd) {
            uint64_t interface_id = is_fsd ? NEVA_MOUNT_PROVIDER_INTERFACE_ID
                : is_vfsd ? NEVA_NAMESPACE_INTERFACE_ID
                : is_authd ? NEVA_AUTH_INTERFACE_ID
                : is_ttyd ? NEVA_TTY_CONTROLLER_INTERFACE_ID
                : NEVA_ACTIVATION_INTERFACE_BASE + unit + 1U;
            context->activation_port[unit] = create_port(
                context->factory, interface_id,
                NEVA_SERVICE_PORT_FLAG_ACTIVATABLE, 8, 32);
            context->activation_remote[unit] =
                (is_fsd || is_vfsd || is_ttyd)
                ? initd_mint_remote_v2(
                      context->activation_port[unit],
                      is_ttyd ? NEVA_OBJECT_TYPE_TTY_CONTROLLER
                      : is_fsd ? NEVA_OBJECT_TYPE_MOUNT_PROVIDER
                               : NEVA_OBJECT_TYPE_NAMESPACE_VIEW,
                      interface_id, 1,
                      is_ttyd
                          ? neva_tty_method_mask(TTY_CONTROLLER_RPC_QUERY)
                                | neva_tty_method_mask(
                                      TTY_CONTROLLER_RPC_OPEN_UART)
                                | neva_tty_method_mask(
                                      TTY_CONTROLLER_RPC_CREATE_PTY)
                                | neva_tty_method_mask(TTY_CONTROLLER_RPC_DUP_CLIENT)
                          : is_fsd
                          ? (1U << (MOUNT_PROVIDER_RPC_QUERY - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_OPEN_ROOT - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_HEALTH - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_FLUSH - 1U))
                                | (1U << (MOUNT_PROVIDER_RPC_PREPARE_UNMOUNT
                                          - 1U))
                          : (1U << (NAMESPACE_RPC_QUERY - 1U))
                                | (1U << (NAMESPACE_RPC_RESOLVE - 1U)),
                      NEVA_REMOTE_FLAG_ALLOW_ASYNC)
                : mint_remote(
                      context->activation_port[unit], interface_id,
                      neva_named_method_mask(SERVICE_ACTIVATION_RPC_RESOLVE)
                          | (is_authd
                                 ? neva_named_method_mask(AUTH_CHANGE_PASSWORD)
                                 : 0U),
                      NEVA_REMOTE_FLAG_ALLOW_ASYNC);
            if (!context->activation_port[unit]
                || !context->activation_remote[unit]) {
                return INIT_STATUS_BACKEND;
            }
            if (is_authd) {
                // SC-SEC-01: Keep AUTOLOGIN (method 2) and SWITCH_USER
                // (method 3) strictly off the public auth remote.
                context->auth_autologin_remote = mint_remote(
                    context->activation_port[unit], interface_id,
                    neva_named_method_mask(2U), NEVA_REMOTE_FLAG_ALLOW_ASYNC);
                context->auth_switch_remote = mint_remote(
                    context->activation_port[unit], interface_id,
                    neva_named_method_mask(3U), NEVA_REMOTE_FLAG_ALLOW_ASYNC);
                if (!context->auth_autologin_remote
                    || !context->auth_switch_remote) {
                    return INIT_STATUS_BACKEND;
                }
            }
            if (is_tcpipd) {
                // SN-NET-01: Mint a dedicated port-22 bind capability
                // (object_id=22) granted strictly to sshd.service, keeping
                // public tcpip restricted to caller_uid == 0 for ports < 1024.
                context->tcpip_sshd_remote = initd_mint_remote_v2(
                    context->activation_port[unit],
                    NEVA_OBJECT_TYPE_REMOTE_OBJECT, interface_id, 22ULL,
                    neva_named_method_mask(SERVICE_ACTIVATION_RPC_RESOLVE),
                    NEVA_REMOTE_FLAG_ALLOW_ASYNC);
                if (!context->tcpip_sshd_remote) {
                    return INIT_STATUS_BACKEND;
                }
            }
        }
    }
    uint32_t namespace_port = context->vfsd_unit >= 0
        ? context->activation_port[context->vfsd_unit] : NEVA_INVALID_HANDLE;
    if (!namespace_port && !NEVA_USB_SERVICE) return INIT_STATUS_BACKEND;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        const InitUnit* definition = &manifest->units[unit];
        if (definition->kind != INIT_UNIT_SERVICE) {
            continue;
        }
        if (NEVA_USB_SERVICE) {
            // The RAM-only qualification profile deliberately launches no VFS.
            // Absence of authority implements its empty roots; reject policy
            // that would silently lose requested filesystem access.
            if (definition->root_mode != INIT_ROOT_EMPTY || definition->private_tmp
                || manifest->fs_rule_count) return INIT_STATUS_BACKEND;
            continue;
        }
        if (initd_unit_executable_is(manifest, unit, "ttyd")) {
            // Root=empty with no filesystem rules is represented by absence of
            // a namespace capability. This also avoids retaining a useless
            // initd handle across driver restarts.
            continue;
        }
        context->unit_namespace[unit] = initd_mint_remote_v2(
            namespace_port, NEVA_OBJECT_TYPE_NAMESPACE_VIEW,
            NEVA_NAMESPACE_INTERFACE_ID,
            NEVA_NAMESPACE_UNIT_VIEW_BASE + unit + 1U,
            (1U << (NAMESPACE_RPC_QUERY - 1U))
                | (1U << (NAMESPACE_RPC_RESOLVE - 1U)),
            NEVA_REMOTE_FLAG_ALLOW_ASYNC);
        if (!context->unit_namespace[unit]) return INIT_STATUS_BACKEND;
    }
    // The administrator catalog view is a port-side policy surface; no normal
    // unit receives its client remote. Drop that unused client capability while
    // retaining the stable port delegated to named.
    (void)sys_handle_close(
        context->catalog_remote[NEVA_NAMED_VIEW_ADMIN - 1U]);
    context->catalog_remote[NEVA_NAMED_VIEW_ADMIN - 1U] = 0;
    InitStatus status = prepare_control(context);
    if (status == INIT_STATUS_OK) {
        // Keep context->control_port open for event-driven queued_calls
        // queries (PERF-02). Drop init_domain since control_binding retains it.
        (void)sys_handle_close(context->init_domain);
        context->init_domain = 0;
    }
    return status;
}
