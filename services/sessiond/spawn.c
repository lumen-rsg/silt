#include "sessiond_internal.h"

uint32_t sessiond_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

NevaDomainLimitsV1 sessiond_limits(uint32_t flags) {
    return (NevaDomainLimitsV1){
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(NevaDomainLimitsV1),
        .flags = flags,
        .max_processes = 512,
        .max_handles = NEVA_DOMAIN_MAX_HANDLES,
        .max_reserved_pages = VM_DOMAIN_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_DOMAIN_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_DOMAIN_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_DOMAIN_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = 128,
    };
}

int sessiond_apply_autologin(uint32_t activation, uint32_t proof) {
    NevaServiceResult authenticated = sys_service_call(
        activation, AUTH_SESSION_AUTOLOGIN, 0, 0, proof, 0,
        NEVA_DEADLINE_INFINITE);
    if (authenticated.status != NEVA_STATUS_OK || !authenticated.handle) {
        return -1;
    }
    uint64_t result = (uint64_t)sys_credential_apply(authenticated.handle);
    if (result != 0) (void)sys_handle_close(authenticated.handle);
    return result == 0 ? 0 : -1;
}

uint32_t sessiond_create_catalog(uint32_t factory) {
    NevaServicePortCreateV1 create = {
        .magic = NEVA_SERVICE_PORT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .queue_limit = 4,
        .inflight_limit = 4,
        .interface_id = NEVA_USER_CATALOG_INTERFACE_BASE + neva_geteuid(),
    };
    int64_t port = (int64_t)sys_rpc(
        factory, PROCESS_FACTORY_RPC_CREATE_SERVICE_PORT,
        (uint64_t)(uintptr_t)&create, sizeof(create));
    return port > 0 && port <= UINT32_MAX ? (uint32_t)port : 0;
}

uint32_t sessiond_bind_catalog(uint32_t port, uint32_t manager_domain,
                             uint32_t expected_generation,
                             uint32_t receive_event) {
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = expected_generation,
        .domain_handle = manager_domain,
        .receive_event_handle = receive_event,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return binding > 0 && binding <= UINT32_MAX ? (uint32_t)binding : 0;
}

uint32_t sessiond_mint_catalog(uint32_t port) {
    NevaRemoteMintV1 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = neva_named_method_mask(NAMED_RPC_LOOKUP)
            | neva_named_method_mask(NAMED_RPC_COUNT)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_GETPGRP)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_GETPGID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_GETSID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_SETPGID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_SETSID)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_KILLPG)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_CREATE_JOB)
            | neva_session_control_method_mask(
                  SESSION_CONTROL_RPC_DUP_OWN_GROUP)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_JOIN_JOB)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_SET_FOREGROUND)
            | neva_session_control_method_mask(SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER),
        .interface_id = NEVA_USER_CATALOG_INTERFACE_BASE + neva_geteuid(),
    };
    int64_t remote = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_MINT_REMOTE,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return remote > 0 && remote <= UINT32_MAX ? (uint32_t)remote : 0;
}

static int append_binding(uint8_t* blob, uint16_t index, uint32_t source,
                          uint32_t rights, const char* name,
                          uint32_t* name_cursor) {
    size_t length = strlen(name);
    if (length == 0 || length > NEVA_BOOTSTRAP_NAME_MAX) return -1;
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    memcpy(blob + *name_cursor, name, length);
    NevaSpawnHandleV1 entry = {
        .source_handle = source,
        .requested_rights = rights,
        .transfer = NEVA_SPAWN_TRANSFER_COPY,
        .name_length = (uint16_t)length,
        .name_offset = *name_cursor,
    };
    memcpy(blob + spec->bindings_offset + (size_t)index * sizeof(entry),
           &entry, sizeof(entry));
    *name_cursor += (uint32_t)length;
    return 0;
}

int64_t sessiond_spawn_shell(uint32_t factory, uint32_t executable,
                           uint32_t domain, uint32_t console,
                           uint32_t system, uint32_t root,
                           uint32_t catalog, uint32_t tty, uint32_t ready,
                           uint32_t tcpip, uint32_t auth, uint32_t power,
                           uint32_t gpu, uint32_t audio, const char* argv0) {
    _Alignas(8) uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint16_t count = 7U + (tcpip ? 1U : 0U) + (auth ? 1U : 0U)
        + (power ? 1U : 0U) + (gpu ? 1U : 0U) + (audio ? 1U : 0U);
    uint16_t idx = 7U;
    size_t arg_bytes = (argv0 && argv0[0]) ? strlen(argv0) + 1U : 0U;
    if (arg_bytes > 64U) return NEVA_STATUS_INVALID_ARGUMENT;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .arguments_length = (uint32_t)arg_bytes,
        .argument_count = arg_bytes ? 1U : 0U,
        .bindings_offset = sizeof(*spec) + (uint32_t)arg_bytes,
        .binding_count = count,
        .flags = NEVA_SPAWN_FLAG_START_SUSPENDED,
        .unit_id = 1,
        .instance_generation = 1,
    };
    if (arg_bytes > 0U) {
        memcpy(blob + spec->arguments_offset, argv0, arg_bytes);
    }
    uint32_t cursor = spec->bindings_offset
        + spec->binding_count * sizeof(NevaSpawnHandleV1);
    spec->names_offset = cursor;
    if (append_binding(blob, 0, console,
                       HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                           | HANDLE_RIGHT_RPC,
                       "console", &cursor) < 0
        || append_binding(blob, 1, system,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                          "system", &cursor) < 0
        || append_binding(blob, 2, root,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_INSPECT,
                          "fs.root", &cursor) < 0
        || append_binding(blob, 3, catalog,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "catalog", &cursor) < 0
        || append_binding(blob, 4, executable,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_EXECUTE
                              | HANDLE_RIGHT_EXECUTE_MAP,
                          "self.exec", &cursor) < 0
        || append_binding(blob, 5, tty,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER,
                          "tty", &cursor) < 0
        || append_binding(blob, 6, ready, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                          "boot.ready", &cursor) < 0
        || (tcpip && append_binding(blob, idx++, tcpip,
                                    HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                                    "tcpip", &cursor) < 0)
        || (auth && append_binding(blob, idx++, auth,
                                   HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                       | HANDLE_RIGHT_TRANSFER,
                                   "auth.login", &cursor) < 0)
        || (power && append_binding(blob, idx++, power,
                                    HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                        | HANDLE_RIGHT_TRANSFER,
                                    "power", &cursor) < 0)
        || (gpu && append_binding(blob, idx++, gpu,
                                  HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                      | HANDLE_RIGHT_INSPECT
                                      | HANDLE_RIGHT_TRANSFER,
                                  "gpu", &cursor) < 0)
        || (audio && append_binding(blob, idx++, audio,
                                    HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                        | HANDLE_RIGHT_INSPECT
                                        | HANDLE_RIGHT_TRANSFER,
                                    "audio", &cursor) < 0)) {
        return NEVA_STATUS_BAD_STATE;
    }
    spec->names_length = cursor - spec->names_offset;
    spec->total_size = cursor;
    return sys_factory_spawn(factory, blob, cursor);
}

int64_t sessiond_spawn_sshd_launcher(uint32_t factory, uint32_t executable,
                                   uint32_t domain, uint32_t console,
                                   uint32_t system, uint32_t root,
                                   uint32_t catalog, uint32_t tcpip,
                                   uint32_t auth, uint32_t power,
                                   uint32_t gpu, uint32_t audio) {
    static const char argv0[] = "sshd-launch";
    _Alignas(8) uint8_t blob[NEVA_SPAWN_SPEC_MAX_BYTES] = { 0 };
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    uint16_t count = 7U + (power ? 1U : 0U) + (gpu ? 1U : 0U)
        + (audio ? 1U : 0U);
    uint16_t idx = 7U;
    *spec = (NevaSpawnSpecV1){
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(*spec),
        .executable_handle = executable,
        .domain_handle = domain,
        .arguments_offset = sizeof(*spec),
        .arguments_length = sizeof(argv0),
        .argument_count = 1,
        .bindings_offset = sizeof(*spec) + sizeof(argv0),
        .binding_count = count,
        .flags = NEVA_SPAWN_FLAG_START_SUSPENDED,
        .unit_id = 1,
        .instance_generation = 1,
    };
    memcpy(blob + spec->arguments_offset, argv0, sizeof(argv0));
    uint32_t cursor = spec->bindings_offset
        + spec->binding_count * sizeof(NevaSpawnHandleV1);
    spec->names_offset = cursor;
    if (append_binding(blob, 0, console,
                       HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                           | HANDLE_RIGHT_RPC,
                       "console", &cursor) < 0
        || append_binding(blob, 1, system,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC,
                          "system", &cursor) < 0
        || append_binding(blob, 2, root,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_INSPECT,
                          "fs.root", &cursor) < 0
        || append_binding(blob, 3, catalog,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "catalog", &cursor) < 0
        || append_binding(blob, 4, executable,
                          HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
                              | HANDLE_RIGHT_EXECUTE
                              | HANDLE_RIGHT_EXECUTE_MAP,
                          "self.exec", &cursor) < 0
        || append_binding(blob, 5, tcpip,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "tcpip", &cursor) < 0
        || append_binding(blob, 6, auth,
                          HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                          "auth", &cursor) < 0
        || (power && append_binding(blob, idx++, power,
                                    HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                        | HANDLE_RIGHT_TRANSFER,
                                    "power", &cursor) < 0)
        || (gpu && append_binding(blob, idx++, gpu,
                                  HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                      | HANDLE_RIGHT_INSPECT
                                      | HANDLE_RIGHT_TRANSFER,
                                  "gpu", &cursor) < 0)
        || (audio && append_binding(blob, idx++, audio,
                                    HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                                        | HANDLE_RIGHT_INSPECT
                                        | HANDLE_RIGHT_TRANSFER,
                                    "audio", &cursor) < 0)) {
        return NEVA_STATUS_BAD_STATE;
    }
    spec->names_length = cursor - spec->names_offset;
    spec->total_size = cursor;
    return sys_factory_spawn(factory, blob, cursor);
}

int64_t sessiond_foreign_domain_probe(uint32_t factory, uint32_t executable,
                                    uint32_t manager_domain) {
    NevaSpawnSpecV1 spec = {
        .magic = NEVA_SPAWN_SPEC_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .header_size = sizeof(spec),
        .total_size = sizeof(spec),
        .executable_handle = executable,
        .domain_handle = manager_domain,
        .arguments_offset = sizeof(spec),
        .bindings_offset = sizeof(spec),
        .names_offset = sizeof(spec),
        .unit_id = 1,
        .instance_generation = 1,
    };
    return sys_factory_spawn(factory, &spec, sizeof(spec));
}

