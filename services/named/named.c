// named — bounded EL0 service discovery and catalog-view policy.

#include "libneva.h"
#include "named.h"

#define INITD_CONTROL_READY    1U
#define INITD_CONTROL_WATCHDOG 2U
#define NAMED_WATCHDOG_INTERVAL_MS 5000ULL

// Dynamic registration RPCs (GAP-04); append-only beyond NAMED_RPC_COUNT.
#define NAMED_RPC_REGISTER   3U
#define NAMED_RPC_UNREGISTER 4U

#define NAMED_TABLE_CAPACITY 32U
#define NAMED_MAX_PER_UID    4U

#define NAMED_VIEW_MASK_PUBLIC (1U << 0)
#define NAMED_VIEW_MASK_SYSTEM (1U << 1)
#define NAMED_VIEW_MASK_ADMIN  (1U << 2)

typedef struct {
    uint8_t active;
    uint8_t is_static;
    uint16_t owner_uid;
    uint32_t handle;
    uint32_t rights;
    uint32_t view_mask;
    char name[NEVA_NAMED_NAME_MAX + 1U];
} NamedEntry;

static NamedEntry g_entries[NAMED_TABLE_CAPACITY];
static uint32_t g_system_handle;
static uint32_t g_control_handle;
static uint32_t g_unit_id;
static uint32_t g_instance_generation;
static uint64_t g_last_watchdog_ms;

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

static void named_audit_log(int warn, const char* event, uint32_t pid,
                            uint32_t uid, const char* target,
                            const char* status) {
    uint64_t ts_ms = g_system_handle
        ? sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0) : 0ULL;
    char line[224];
    size_t pos = 0;
    line[0] = '\0';
    pos = audit_append_str(line, sizeof(line), pos, "AUDIT: ts_ms=");
    pos = audit_append_u64(line, sizeof(line), pos, ts_ms);
    pos = audit_append_str(line, sizeof(line), pos, " svc=named event=");
    pos = audit_append_str(line, sizeof(line), pos, event);
    pos = audit_append_str(line, sizeof(line), pos, " pid=");
    pos = audit_append_u64(line, sizeof(line), pos, pid);
    pos = audit_append_str(line, sizeof(line), pos, " uid=");
    pos = audit_append_u64(line, sizeof(line), pos, uid);
    pos = audit_append_str(line, sizeof(line), pos, " target=");
    pos = audit_append_str(line, sizeof(line), pos,
                           (target && target[0]) ? target : "-");
    pos = audit_append_str(line, sizeof(line), pos, " status=");
    pos = audit_append_str(line, sizeof(line), pos, status);
    if (warn) neva_log_warn(line);
    else neva_log_info(line);
}

static uint32_t view_mask_for(NevaNamedView view) {
    if (view == NEVA_NAMED_VIEW_PUBLIC) return NAMED_VIEW_MASK_PUBLIC;
    if (view == NEVA_NAMED_VIEW_SYSTEM) return NAMED_VIEW_MASK_SYSTEM;
    if (view == NEVA_NAMED_VIEW_ADMIN) return NAMED_VIEW_MASK_ADMIN;
    return 0U;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int canonical_name(const char* name, uint32_t bytes) {
    if (!name || bytes < 2U || bytes > NEVA_NAMED_NAME_MAX + 1U
        || name[bytes - 1U] != '\0') {
        return 0;
    }
    for (uint32_t index = 0; index + 1U < bytes; index++) {
        char c = name[index];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
              || (c >= '0' && c <= '9') || c == '.' || c == '_'
              || c == '-')) {
            return 0;
        }
    }
    return 1;
}

// Verify that name starts with exact "user.<uid>." followed by >= 1 character.
static int matches_user_namespace(const char* name, uint16_t uid) {
    char prefix[24];
    size_t pos = 0;
    prefix[0] = '\0';
    pos = audit_append_str(prefix, sizeof(prefix), pos, "user.");
    pos = audit_append_u64(prefix, sizeof(prefix), pos, uid);
    pos = audit_append_str(prefix, sizeof(prefix), pos, ".");
    return strncmp(name, prefix, pos) == 0 && name[pos] != '\0';
}

static uint32_t count_active_entries(void) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (g_entries[i].active) count++;
    }
    return count;
}

static uint32_t count_uid_entries(uint16_t uid) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (g_entries[i].active && !g_entries[i].is_static
            && g_entries[i].owner_uid == uid) {
            count++;
        }
    }
    return count;
}

static NamedEntry* find_entry(const char* name) {
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (g_entries[i].active && strcmp(g_entries[i].name, name) == 0) {
            return &g_entries[i];
        }
    }
    return NULL;
}

static NamedEntry* alloc_entry(void) {
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (!g_entries[i].active) return &g_entries[i];
    }
    return NULL;
}

static void add_static_entry(const char* name, uint32_t rights,
                             uint32_t view_mask) {
    uint32_t handle = startup_handle(name, 0);
    size_t len = strlen(name);
    if (!handle || len == 0 || len > NEVA_NAMED_NAME_MAX) return;
    NamedEntry* slot = alloc_entry();
    if (!slot) return;
    memset(slot, 0, sizeof(*slot));
    slot->active = 1;
    slot->is_static = 1;
    slot->owner_uid = 0;
    slot->handle = handle;
    slot->rights = rights | HANDLE_RIGHT_TRANSFER;
    slot->view_mask = view_mask;
    memcpy(slot->name, name, len + 1U);
}

static uint32_t bind_view(const char* port_name, uint32_t receive_event,
                          uint32_t* port_out) {
    uint32_t port = startup_handle(port_name, NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!port || !domain || !receive_event) return NEVA_INVALID_HANDLE;
    NevaServicePortInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = receive_event,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    if (binding > 0 && binding <= UINT32_MAX) {
        if (port_out) *port_out = port;
        return (uint32_t)binding;
    }
    return NEVA_INVALID_HANDLE;
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) sys_exit(1);
    g_control_handle = control;
    g_unit_id = startup->unit_id;
    g_instance_generation = startup->instance_generation;
    g_last_watchdog_ms = g_system_handle
        ? sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0) : 0ULL;
}

static void maybe_send_watchdog(uint64_t now_ms) {
    if (!g_control_handle
        || now_ms - g_last_watchdog_ms < NAMED_WATCHDOG_INTERVAL_MS) {
        return;
    }
    g_last_watchdog_ms = now_ms;
    uint64_t deadline = (now_ms + 2000ULL) * 1000000ULL;
    (void)sys_service_call(
        g_control_handle, INITD_CONTROL_WATCHDOG, g_unit_id,
        g_instance_generation, 0, 0, deadline);
}

static void serve_one(uint32_t binding, NevaNamedView view, uint64_t deadline) {
    NevaServiceInvocation invocation = sys_service_recv(binding, deadline);
    if (invocation.status != NEVA_STATUS_OK) return;

    if (invocation.method == NAMED_RPC_COUNT) {
        uint64_t result = view == NEVA_NAMED_VIEW_ADMIN
            ? count_active_entries()
            : (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        if (invocation.handle) (void)sys_handle_close(invocation.handle);
        if (invocation.second_handle) {
            (void)sys_handle_close(invocation.second_handle);
        }
        (void)sys_service_reply(binding, invocation.invocation, result, 0);
        return;
    }

    // Copy payload name out of USER_IPCBUF_BASE immediately.
    char name[NEVA_NAMED_NAME_MAX + 1U];
    int valid_name = invocation.payload_length >= 2U
        && invocation.payload_length <= sizeof(name)
        && canonical_name((const char*)(uintptr_t)invocation.arg0,
                          invocation.payload_length);
    if (valid_name) {
        memcpy(name, (const char*)(uintptr_t)invocation.arg0,
               invocation.payload_length);
    } else {
        name[0] = '\0';
    }

    if (invocation.method == NAMED_RPC_LOOKUP) {
        if (invocation.handle) (void)sys_handle_close(invocation.handle);
        if (invocation.second_handle) {
            (void)sys_handle_close(invocation.second_handle);
        }
        if (!valid_name) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        NamedEntry* entry = find_entry(name);
        if (!entry) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        if ((entry->view_mask & view_mask_for(view)) == 0U) {
            named_audit_log(1, "lookup", invocation.caller_pid,
                            invocation.caller_euid, name, "deny_acl");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }
        uint32_t duplicate = sys_handle_dup(entry->handle, entry->rights);
        if (!duplicate) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            return;
        }
        NevaStatus status = sys_service_reply(
            binding, invocation.invocation, NEVA_STATUS_OK, duplicate);
        if (status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
        return;
    }

    if (invocation.method == NAMED_RPC_REGISTER) {
        if (invocation.second_handle) {
            (void)sys_handle_close(invocation.second_handle);
        }
        if (!valid_name || !invocation.handle) {
            if (invocation.handle) (void)sys_handle_close(invocation.handle);
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        // Confinement policy (GAP-04): non-root callers (and any caller on the
        // PUBLIC view) are strictly confined to user.<euid>.* names.
        int allow_global = invocation.caller_euid == 0U
            && (view == NEVA_NAMED_VIEW_ADMIN || view == NEVA_NAMED_VIEW_SYSTEM);
        if (!allow_global
            && !matches_user_namespace(name, invocation.caller_euid)) {
            (void)sys_handle_close(invocation.handle);
            named_audit_log(1, "register", invocation.caller_pid,
                            invocation.caller_euid, name, "deny_namespace");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }
        NamedEntry* existing = find_entry(name);
        if (existing) {
            int can_replace = !existing->is_static
                && (existing->owner_uid == invocation.caller_euid
                    || (invocation.caller_euid == 0U
                        && view == NEVA_NAMED_VIEW_ADMIN));
            if (!can_replace) {
                (void)sys_handle_close(invocation.handle);
                named_audit_log(1, "register", invocation.caller_pid,
                                invocation.caller_euid, name, "deny_exists");
                (void)sys_service_reply(
                    binding, invocation.invocation,
                    (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
                return;
            }
        } else if (invocation.caller_euid != 0U
                   && count_uid_entries(invocation.caller_euid)
                          >= NAMED_MAX_PER_UID) {
            (void)sys_handle_close(invocation.handle);
            named_audit_log(1, "register", invocation.caller_pid,
                            invocation.caller_euid, name, "deny_quota");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_QUOTA_EXCEEDED, 0);
            return;
        }

        NamedEntry* slot = existing ? existing : alloc_entry();
        if (!slot) {
            (void)sys_handle_close(invocation.handle);
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED, 0);
            return;
        }

        uint32_t safe_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        uint32_t durable = sys_handle_dup(invocation.handle, safe_rights);
        (void)sys_handle_close(invocation.handle);
        if (!durable) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            return;
        }
        if (existing && existing->handle) {
            (void)sys_handle_close(existing->handle);
        }
        uint32_t requested_mask = (uint32_t)(invocation.arg1
            & (NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_SYSTEM
               | NAMED_VIEW_MASK_ADMIN));
        uint32_t mask = allow_global
            ? (requested_mask ? (requested_mask | NAMED_VIEW_MASK_ADMIN)
                              : (NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_SYSTEM
                                 | NAMED_VIEW_MASK_ADMIN))
            : (NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_ADMIN);
        slot->active = 1;
        slot->is_static = 0;
        slot->owner_uid = invocation.caller_euid;
        slot->handle = durable;
        slot->rights = safe_rights;
        slot->view_mask = mask;
        memcpy(slot->name, name, invocation.payload_length);

        named_audit_log(0, "register", invocation.caller_pid,
                        invocation.caller_euid, name, "ok");
        (void)sys_service_reply(binding, invocation.invocation,
                                NEVA_STATUS_OK, 0);
        return;
    }

    if (invocation.method == NAMED_RPC_UNREGISTER) {
        if (invocation.handle) (void)sys_handle_close(invocation.handle);
        if (invocation.second_handle) {
            (void)sys_handle_close(invocation.second_handle);
        }
        if (!valid_name) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        NamedEntry* entry = find_entry(name);
        if (!entry) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        int allowed = !entry->is_static
            && (entry->owner_uid == invocation.caller_euid
                || (invocation.caller_euid == 0U
                    && view == NEVA_NAMED_VIEW_ADMIN));
        if (!allowed) {
            named_audit_log(1, "unregister", invocation.caller_pid,
                            invocation.caller_euid, name, "deny");
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }
        if (entry->handle) (void)sys_handle_close(entry->handle);
        memset(entry, 0, sizeof(*entry));
        named_audit_log(0, "unregister", invocation.caller_pid,
                        invocation.caller_euid, name, "ok");
        (void)sys_service_reply(binding, invocation.invocation,
                                NEVA_STATUS_OK, 0);
        return;
    }

    if (invocation.handle) (void)sys_handle_close(invocation.handle);
    if (invocation.second_handle) {
        (void)sys_handle_close(invocation.second_handle);
    }
    (void)sys_service_reply(
        binding, invocation.invocation,
        (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
}

void main(void) {
    g_system_handle = startup_handle("system", 0);
    if (!g_system_handle) {
        neva_log_err("named: bootstrap system missing");
        sys_exit(1);
    }

    static const char* const port_names[3] = {
        "public.port", "system.port", "admin.port",
    };
    static const NevaNamedView views[3] = {
        NEVA_NAMED_VIEW_PUBLIC,
        NEVA_NAMED_VIEW_SYSTEM,
        NEVA_NAMED_VIEW_ADMIN,
    };

    uint32_t events[3] = { 0 };
    uint32_t ports[3] = { 0 };
    uint32_t bindings[3] = { 0 };
    for (uint32_t i = 0; i < 3U; i++) {
        int64_t ev = sys_event_create(0, UINT64_MAX);
        if (ev <= 0 || ev > UINT32_MAX) {
            neva_log_err("named: receive event creation failed");
            sys_exit(1);
        }
        events[i] = (uint32_t)ev;
        bindings[i] = bind_view(port_names[i], events[i], &ports[i]);
        if (!bindings[i]) {
            neva_log_err("named: view binding failed");
            sys_exit(1);
        }
    }

    // Per-view ACL separation (SC-SEC-04, SC-SEC-06):
    // - PUBLIC receives only unprivileged login/network remotes ("auth", "tcpip").
    // - "console" is restricted to SYSTEM/ADMIN views.
    // - "power" is restricted strictly to ADMIN view.
    add_static_entry("auth", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                     NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_SYSTEM
                         | NAMED_VIEW_MASK_ADMIN);
    add_static_entry("tcpip", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                     NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_SYSTEM
                         | NAMED_VIEW_MASK_ADMIN);
    add_static_entry("console",
                     HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                     NAMED_VIEW_MASK_SYSTEM | NAMED_VIEW_MASK_ADMIN);
    add_static_entry("power", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                     NAMED_VIEW_MASK_ADMIN);
    add_static_entry("initd.admin", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
                     NAMED_VIEW_MASK_ADMIN);

    neva_log_ok("NAMED_READY: PASS");
    notify_ready();

    // Single-threaded event-multiplexed loop eliminates concurrent
    // multi-thread USER_IPCBUF_BASE races (SC-SEC-03 / SYS-02).
    for (;;) {
        int progressed = 0;
        for (uint32_t i = 0; i < 3U; i++) {
            NevaServicePortInfoV1 info = { 0 };
            if ((NevaStatus)(int64_t)sys_rpc(
                    ports[i], SERVICE_PORT_RPC_QUERY,
                    (uint64_t)(uintptr_t)&info, sizeof(info))
                    != NEVA_STATUS_OK
                || info.queued_calls == 0) {
                continue;
            }
            uint64_t now_ms = sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0);
            serve_one(bindings[i], views[i], (now_ms + 10U) * 1000000ULL);
            progressed = 1;
        }
        uint64_t now_ms = sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0);
        maybe_send_watchdog(now_ms);
        if (progressed) continue;
        uint64_t wake_ns = (now_ms + NAMED_WATCHDOG_INTERVAL_MS) * 1000000ULL;
        (void)sys_event_wait_any(events, 3U, wake_ns, 0);
    }
}
