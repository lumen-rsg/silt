// named — bounded EL0 service discovery and catalog-view policy.

#include "libneva.h"
#include "named.h"

#define INITD_CONTROL_READY    1U
#define INITD_CONTROL_WATCHDOG 2U
#define NAMED_WATCHDOG_INTERVAL_MS 5000ULL

// Dynamic registration RPCs (GAP-04); append-only beyond NAMED_RPC_COUNT.
#define NAMED_RPC_REGISTER   3U
#define NAMED_RPC_UNREGISTER 4U

#define NAMED_STATIC_CAPACITY  8U
#define NAMED_STATIC_BUCKETS   32U
#define NAMED_TABLE_CAPACITY   32U
#define NAMED_HASH_BUCKETS     64U
#define NAMED_HASH_EMPTY       0xFFU
#define NAMED_HASH_TOMBSTONE   0xFEU
#define NAMED_MAX_PER_UID      4U

#define NAMED_VIEW_MASK_PUBLIC (1U << 0)
#define NAMED_VIEW_MASK_SYSTEM (1U << 1)
#define NAMED_VIEW_MASK_ADMIN  (1U << 2)

#define NAMED_AUDIT_WARN_BURST 8U
#define NAMED_AUDIT_WINDOW_MS  1000ULL

typedef struct {
    uint8_t active;
    uint8_t is_static;
    uint8_t owner_only;
    uint8_t name_len;
    uint16_t owner_uid;
    uint32_t handle;
    uint32_t rights;
    uint32_t view_mask;
    uint32_t hash;
    char name[NEVA_NAMED_NAME_MAX + 1U];
} NamedEntry;

typedef struct {
    uint32_t binding;
    NevaNamedView view;
} NamedViewWorker;

// Immutable static catalog (populated before spawning worker threads -> 100%
// lock-free O(1) lookup for "auth", "tcpip", "console", "power", "initd.admin").
static NamedEntry g_static_entries[NAMED_STATIC_CAPACITY];
static uint8_t g_static_hash[NAMED_STATIC_BUCKETS];
static uint32_t g_static_count;

// Dynamic catalog protected by binary-event mutex g_dyn_lock (no libgcc atomics).
static uint32_t g_dyn_lock;
static NamedEntry g_dyn_entries[NAMED_TABLE_CAPACITY];
static uint8_t g_dyn_hash[NAMED_HASH_BUCKETS];
static uint32_t g_dyn_count;
static uint32_t g_dyn_tombstones;

static uint32_t g_system_handle;
static uint32_t g_control_handle;
static uint32_t g_unit_id;
static uint32_t g_instance_generation;
static uint64_t g_last_watchdog_ms;
static int64_t g_watchdog_slot = -1;

// Rate-limiter for ACL denial audit warnings (PERF-SILT-15).
static uint64_t g_warn_window_start_ms;
static uint32_t g_warn_window_count;

static void dyn_lock(void) {
    while (sys_event_wait(g_dyn_lock, NEVA_DEADLINE_INFINITE, 0)
           == NEVA_STATUS_INTERRUPTED) {
    }
}

static void dyn_unlock(void) {
    (void)sys_event_signal(g_dyn_lock, 1);
}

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
    if (warn) {
        dyn_lock();
        if (ts_ms < g_warn_window_start_ms
            || ts_ms - g_warn_window_start_ms >= NAMED_AUDIT_WINDOW_MS) {
            g_warn_window_start_ms = ts_ms;
            g_warn_window_count = 0;
        }
        int allow = g_warn_window_count < NAMED_AUDIT_WARN_BURST;
        if (allow) g_warn_window_count++;
        dyn_unlock();
        if (!allow) return;
    }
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

// Single-pass name validation + FNV-1a hash (SILT-H36).
static int canonical_name_hash(const char* name, uint32_t bytes,
                               uint32_t* hash_out) {
    if (!name || bytes < 2U || bytes > NEVA_NAMED_NAME_MAX + 1U
        || name[bytes - 1U] != '\0') {
        return 0;
    }
    uint32_t h = 2166136261U;
    for (uint32_t index = 0; index + 1U < bytes; index++) {
        char c = name[index];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
              || (c >= '0' && c <= '9') || c == '.' || c == '_'
              || c == '-')) {
            return 0;
        }
        h ^= (uint8_t)c;
        h *= 16777619U;
    }
    *hash_out = h;
    return 1;
}

static uint32_t fnv1a_cstr(const char* s, uint8_t* len_out) {
    uint32_t h = 2166136261U;
    uint8_t len = 0;
    while (s[len]) {
        h ^= (uint8_t)s[len];
        h *= 16777619U;
        len++;
    }
    if (len_out) *len_out = len;
    return h;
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

static int is_user_namespace_name(const char* name) {
    return name && strncmp(name, "user.", 5U) == 0 && name[5] != '\0';
}

static const NamedEntry* find_static_entry(const char* name, uint8_t name_len,
                                           uint32_t hash) {
    uint32_t mask = NAMED_STATIC_BUCKETS - 1U;
    for (uint32_t probe = 0; probe < NAMED_STATIC_BUCKETS; probe++) {
        uint8_t idx = g_static_hash[(hash + probe) & mask];
        if (idx == NAMED_HASH_EMPTY) return NULL;
        const NamedEntry* e = &g_static_entries[idx];
        if (e->hash == hash && e->name_len == name_len
            && memcmp(e->name, name, name_len) == 0) {
            return e;
        }
    }
    return NULL;
}

static void dyn_hash_rebuild_locked(void) {
    memset(g_dyn_hash, NAMED_HASH_EMPTY, sizeof(g_dyn_hash));
    g_dyn_tombstones = 0;
    uint32_t mask = NAMED_HASH_BUCKETS - 1U;
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (!g_dyn_entries[i].active) continue;
        uint32_t h = g_dyn_entries[i].hash;
        for (uint32_t probe = 0; probe < NAMED_HASH_BUCKETS; probe++) {
            uint32_t b = (h + probe) & mask;
            if (g_dyn_hash[b] == NAMED_HASH_EMPTY) {
                g_dyn_hash[b] = (uint8_t)i;
                break;
            }
        }
    }
}

static NamedEntry* find_dyn_entry_locked(const char* name, uint8_t name_len,
                                         uint32_t hash, uint32_t* bucket_out) {
    uint32_t mask = NAMED_HASH_BUCKETS - 1U;
    for (uint32_t probe = 0; probe < NAMED_HASH_BUCKETS; probe++) {
        uint32_t b = (hash + probe) & mask;
        uint8_t idx = g_dyn_hash[b];
        if (idx == NAMED_HASH_EMPTY) return NULL;
        if (idx == NAMED_HASH_TOMBSTONE) continue;
        NamedEntry* e = &g_dyn_entries[idx];
        if (e->active && e->hash == hash && e->name_len == name_len
            && memcmp(e->name, name, name_len) == 0) {
            if (bucket_out) *bucket_out = b;
            return e;
        }
    }
    return NULL;
}

static uint32_t count_uid_entries_locked(uint16_t uid) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (g_dyn_entries[i].active && g_dyn_entries[i].owner_uid == uid) {
            count++;
        }
    }
    return count;
}

static int alloc_dyn_slot_locked(void) {
    for (uint32_t i = 0; i < NAMED_TABLE_CAPACITY; i++) {
        if (!g_dyn_entries[i].active) return (int)i;
    }
    return -1;
}

static void insert_dyn_hash_locked(uint8_t slot_idx, uint32_t hash) {
    if (g_dyn_tombstones >= 16U) {
        dyn_hash_rebuild_locked();
        return;
    }
    uint32_t mask = NAMED_HASH_BUCKETS - 1U;
    for (uint32_t probe = 0; probe < NAMED_HASH_BUCKETS; probe++) {
        uint32_t b = (hash + probe) & mask;
        uint8_t cur = g_dyn_hash[b];
        if (cur == NAMED_HASH_EMPTY || cur == NAMED_HASH_TOMBSTONE) {
            if (cur == NAMED_HASH_TOMBSTONE && g_dyn_tombstones > 0) {
                g_dyn_tombstones--;
            }
            g_dyn_hash[b] = slot_idx;
            return;
        }
    }
}

static void add_static_entry(const char* name, uint32_t rights,
                             uint32_t view_mask) {
    uint32_t handle = startup_handle(name, 0);
    uint8_t len = 0;
    uint32_t hash = fnv1a_cstr(name, &len);
    if (!handle || len == 0 || len > NEVA_NAMED_NAME_MAX
        || g_static_count >= NAMED_STATIC_CAPACITY) {
        return;
    }
    uint32_t idx = g_static_count++;
    NamedEntry* slot = &g_static_entries[idx];
    memset(slot, 0, sizeof(*slot));
    slot->active = 1;
    slot->is_static = 1;
    slot->owner_uid = 0;
    slot->handle = handle;
    slot->rights = rights | HANDLE_RIGHT_TRANSFER;
    slot->view_mask = view_mask;
    slot->hash = hash;
    slot->name_len = len;
    memcpy(slot->name, name, (size_t)len + 1U);

    uint32_t mask = NAMED_STATIC_BUCKETS - 1U;
    for (uint32_t probe = 0; probe < NAMED_STATIC_BUCKETS; probe++) {
        uint32_t b = (hash + probe) & mask;
        if (g_static_hash[b] == NAMED_HASH_EMPTY) {
            g_static_hash[b] = (uint8_t)idx;
            break;
        }
    }
}

static uint32_t bind_view(const char* port_name) {
    uint32_t port = startup_handle(port_name, NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!port || !domain) return NEVA_INVALID_HANDLE;
    NevaServicePortInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    // Leave receive_event_handle = 0 so the kernel allocates an internal binary
    // receive event (max_count = 1), preventing token-accumulation spin.
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = 0,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return binding > 0 && binding <= UINT32_MAX ? (uint32_t)binding
                                                : NEVA_INVALID_HANDLE;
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
    if (!g_control_handle || now_ms < g_last_watchdog_ms
        || now_ms - g_last_watchdog_ms < NAMED_WATCHDOG_INTERVAL_MS) {
        return;
    }
    if (g_watchdog_slot >= 0) {
        NevaServiceResult prev = sys_service_wait((uint64_t)g_watchdog_slot, 0);
        if (prev.status == NEVA_STATUS_WOULD_BLOCK) {
            // Defer retry by 100 ms so the recv deadline does not spin.
            g_last_watchdog_ms = (now_ms + 100ULL > NAMED_WATCHDOG_INTERVAL_MS)
                ? (now_ms + 100ULL - NAMED_WATCHDOG_INTERVAL_MS) : 0ULL;
            return;
        }
        g_watchdog_slot = -1;
    }
    g_last_watchdog_ms = now_ms;
    uint64_t deadline = (now_ms + 2000ULL) * 1000000ULL;
    int64_t slot = sys_service_async_call(
        g_control_handle, INITD_CONTROL_WATCHDOG, g_unit_id,
        g_instance_generation, 0, 0, deadline);
    if (slot >= 0) {
        g_watchdog_slot = slot;
    } else if (slot == NEVA_STATUS_ACCESS_DENIED) {
        (void)sys_service_call(
            g_control_handle, INITD_CONTROL_WATCHDOG, g_unit_id,
            g_instance_generation, 0, 0, deadline);
    }
}

static void serve_invocation(uint32_t binding, NevaNamedView view,
                             const NevaServiceInvocation* invocation) {
    if (invocation->method == NAMED_RPC_COUNT) {
        uint64_t result;
        if (view == NEVA_NAMED_VIEW_ADMIN) {
            dyn_lock();
            result = (uint64_t)(g_static_count + g_dyn_count);
            dyn_unlock();
        } else {
            result = (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        if (invocation->handle) (void)sys_handle_close(invocation->handle);
        if (invocation->second_handle) {
            (void)sys_handle_close(invocation->second_handle);
        }
        (void)sys_service_reply(binding, invocation->invocation, result, 0);
        return;
    }

    // Copy payload name out of per-thread private IPC window (invocation->arg0).
    char name[NEVA_NAMED_NAME_MAX + 1U];
    uint32_t name_hash = 0;
    uint8_t name_len = 0;
    int valid_name = invocation->payload_length >= 2U
        && invocation->payload_length <= sizeof(name)
        && canonical_name_hash((const char*)(uintptr_t)invocation->arg0,
                               invocation->payload_length, &name_hash);
    if (valid_name) {
        name_len = (uint8_t)(invocation->payload_length - 1U);
        memcpy(name, (const char*)(uintptr_t)invocation->arg0,
               invocation->payload_length);
    } else {
        name[0] = '\0';
    }

    if (invocation->method == NAMED_RPC_LOOKUP) {
        if (invocation->handle) (void)sys_handle_close(invocation->handle);
        if (invocation->second_handle) {
            (void)sys_handle_close(invocation->second_handle);
        }
        if (!valid_name) {
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        uint32_t vmask = view_mask_for(view);

        // Lock-free O(1) fast path for immutable static entries (SILT-H36).
        const NamedEntry* sentry = find_static_entry(name, name_len, name_hash);
        if (sentry) {
            if ((sentry->view_mask & vmask) == 0U) {
                named_audit_log(1, "lookup", invocation->caller_pid,
                                invocation->caller_euid, name, "deny_acl");
                (void)sys_service_reply(
                    binding, invocation->invocation,
                    (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
                return;
            }
            uint32_t duplicate = sys_handle_dup(sentry->handle, sentry->rights);
            if (!duplicate) {
                (void)sys_service_reply(
                    binding, invocation->invocation,
                    (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
                return;
            }
            NevaStatus status = sys_service_reply(
                binding, invocation->invocation, NEVA_STATUS_OK, duplicate);
            if (status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
            return;
        }

        // Dynamic table O(1) lookup under g_dyn_lock.
        uint32_t duplicate = 0;
        NevaStatus err = NEVA_STATUS_NOT_FOUND;
        int deny_acl = 0;
        if (__atomic_load_n(&g_dyn_count, __ATOMIC_ACQUIRE) > 0) {
            dyn_lock();
            NamedEntry* dentry = find_dyn_entry_locked(
                name, name_len, name_hash, NULL);
            if (dentry) {
                int view_allowed = (dentry->view_mask & vmask) != 0U;
                int owner_allowed = !dentry->owner_only
                    || invocation->caller_euid == dentry->owner_uid
                    || invocation->caller_euid == 0U
                    || view == NEVA_NAMED_VIEW_ADMIN;
                if (!view_allowed || !owner_allowed) {
                    deny_acl = 1;
                    err = NEVA_STATUS_ACCESS_DENIED;
                } else {
                    duplicate = sys_handle_dup(dentry->handle, dentry->rights);
                    err = duplicate ? NEVA_STATUS_OK : NEVA_STATUS_NO_MEMORY;
                }
            }
            dyn_unlock();
        }
        if (deny_acl) {
            named_audit_log(1, "lookup", invocation->caller_pid,
                            invocation->caller_euid, name, "deny_acl");
        }
        if (err != NEVA_STATUS_OK) {
            (void)sys_service_reply(
                binding, invocation->invocation, (uint64_t)(int64_t)err, 0);
            return;
        }
        NevaStatus status = sys_service_reply(
            binding, invocation->invocation, NEVA_STATUS_OK, duplicate);
        if (status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
        return;
    }

    if (invocation->method == NAMED_RPC_REGISTER) {
        if (invocation->second_handle) {
            (void)sys_handle_close(invocation->second_handle);
        }
        if (!valid_name || !invocation->handle) {
            if (invocation->handle) (void)sys_handle_close(invocation->handle);
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        // Confinement policy (GAP-04): non-root callers (and any caller on the
        // PUBLIC view) are strictly confined to user.<euid>.* names.
        int allow_global = invocation->caller_euid == 0U
            && (view == NEVA_NAMED_VIEW_ADMIN || view == NEVA_NAMED_VIEW_SYSTEM);
        if (!allow_global
            && !matches_user_namespace(name, invocation->caller_euid)) {
            (void)sys_handle_close(invocation->handle);
            named_audit_log(1, "register", invocation->caller_pid,
                            invocation->caller_euid, name, "deny_namespace");
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }
        // Never allow overwriting immutable static entries.
        if (find_static_entry(name, name_len, name_hash) != NULL) {
            (void)sys_handle_close(invocation->handle);
            named_audit_log(1, "register", invocation->caller_pid,
                            invocation->caller_euid, name, "deny_exists");
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }

        uint32_t safe_rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
            | HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER;
        uint32_t durable = sys_handle_dup(invocation->handle, safe_rights);
        (void)sys_handle_close(invocation->handle);
        if (!durable) {
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            return;
        }

        uint32_t requested_mask = (uint32_t)(invocation->arg1
            & (NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_SYSTEM
               | NAMED_VIEW_MASK_ADMIN));
        uint32_t mask = allow_global
            ? (requested_mask ? (requested_mask | NAMED_VIEW_MASK_ADMIN)
                              : (NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_SYSTEM
                                 | NAMED_VIEW_MASK_ADMIN))
            : (NAMED_VIEW_MASK_PUBLIC | NAMED_VIEW_MASK_ADMIN);
        uint8_t owner_only = (!allow_global || is_user_namespace_name(name))
            ? 1U : 0U;

        NevaStatus reply = NEVA_STATUS_OK;
        const char* deny_reason = NULL;
        uint32_t old_handle = 0;

        dyn_lock();
        NamedEntry* existing = find_dyn_entry_locked(
            name, name_len, name_hash, NULL);
        if (existing) {
            int can_replace = existing->owner_uid == invocation->caller_euid
                || (invocation->caller_euid == 0U
                    && view == NEVA_NAMED_VIEW_ADMIN);
            if (!can_replace) {
                reply = NEVA_STATUS_ACCESS_DENIED;
                deny_reason = "deny_exists";
            } else {
                old_handle = existing->handle;
                existing->owner_uid = invocation->caller_euid;
                existing->owner_only = owner_only;
                existing->handle = durable;
                existing->rights = safe_rights;
                existing->view_mask = mask;
                durable = 0;
            }
        } else if (invocation->caller_euid != 0U
                   && count_uid_entries_locked(invocation->caller_euid)
                          >= NAMED_MAX_PER_UID) {
            reply = NEVA_STATUS_QUOTA_EXCEEDED;
            deny_reason = "deny_quota";
        } else {
            int slot_idx = alloc_dyn_slot_locked();
            if (slot_idx < 0) {
                reply = NEVA_STATUS_LIMIT_REACHED;
            } else {
                NamedEntry* slot = &g_dyn_entries[slot_idx];
                slot->active = 1;
                slot->is_static = 0;
                slot->owner_only = owner_only;
                slot->owner_uid = invocation->caller_euid;
                slot->handle = durable;
                slot->rights = safe_rights;
                slot->view_mask = mask;
                slot->hash = name_hash;
                slot->name_len = name_len;
                memcpy(slot->name, name, (size_t)name_len + 1U);
                insert_dyn_hash_locked((uint8_t)slot_idx, name_hash);
                __atomic_store_n(&g_dyn_count, g_dyn_count + 1U,
                                 __ATOMIC_RELEASE);
                durable = 0;
            }
        }
        dyn_unlock();

        if (old_handle) (void)sys_handle_close(old_handle);
        if (durable) (void)sys_handle_close(durable);
        if (reply == NEVA_STATUS_OK) {
            named_audit_log(0, "register", invocation->caller_pid,
                            invocation->caller_euid, name, "ok");
        } else if (deny_reason) {
            named_audit_log(1, "register", invocation->caller_pid,
                            invocation->caller_euid, name, deny_reason);
        }
        (void)sys_service_reply(binding, invocation->invocation,
                                (uint64_t)(int64_t)reply, 0);
        return;
    }

    if (invocation->method == NAMED_RPC_UNREGISTER) {
        if (invocation->handle) (void)sys_handle_close(invocation->handle);
        if (invocation->second_handle) {
            (void)sys_handle_close(invocation->second_handle);
        }
        if (!valid_name) {
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (find_static_entry(name, name_len, name_hash) != NULL) {
            named_audit_log(1, "unregister", invocation->caller_pid,
                            invocation->caller_euid, name, "deny");
            (void)sys_service_reply(
                binding, invocation->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }

        NevaStatus reply = NEVA_STATUS_NOT_FOUND;
        uint32_t old_handle = 0;
        dyn_lock();
        uint32_t bucket = 0;
        NamedEntry* entry = find_dyn_entry_locked(
            name, name_len, name_hash, &bucket);
        if (entry) {
            int allowed = entry->owner_uid == invocation->caller_euid
                || (invocation->caller_euid == 0U
                    && view == NEVA_NAMED_VIEW_ADMIN);
            if (!allowed) {
                reply = NEVA_STATUS_ACCESS_DENIED;
            } else {
                old_handle = entry->handle;
                memset(entry, 0, sizeof(*entry));
                g_dyn_hash[bucket] = NAMED_HASH_TOMBSTONE;
                g_dyn_tombstones++;
                if (g_dyn_count > 0) {
                    __atomic_store_n(&g_dyn_count, g_dyn_count - 1U,
                                     __ATOMIC_RELEASE);
                }
                reply = NEVA_STATUS_OK;
            }
        }
        dyn_unlock();

        if (old_handle) (void)sys_handle_close(old_handle);
        if (reply == NEVA_STATUS_OK) {
            named_audit_log(0, "unregister", invocation->caller_pid,
                            invocation->caller_euid, name, "ok");
        } else if (reply == NEVA_STATUS_ACCESS_DENIED) {
            named_audit_log(1, "unregister", invocation->caller_pid,
                            invocation->caller_euid, name, "deny");
        }
        (void)sys_service_reply(binding, invocation->invocation,
                                (uint64_t)(int64_t)reply, 0);
        return;
    }

    if (invocation->handle) (void)sys_handle_close(invocation->handle);
    if (invocation->second_handle) {
        (void)sys_handle_close(invocation->second_handle);
    }
    (void)sys_service_reply(
        binding, invocation->invocation,
        (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
}

static void named_view_worker_entry(uint64_t arg) {
    const NamedViewWorker* w = (const NamedViewWorker*)(uintptr_t)arg;
    for (;;) {
        NevaServiceInvocation inv = sys_service_recv(
            w->binding, NEVA_DEADLINE_INFINITE);
        if (inv.status != NEVA_STATUS_OK) continue;
        serve_invocation(w->binding, w->view, &inv);
    }
}

void main(void) {
    g_system_handle = startup_handle("system", 0);
    if (!g_system_handle) {
        neva_log_err("named: bootstrap system missing");
        sys_exit(1);
    }

    int64_t lock_ev = sys_event_create(1, 1);
    if (lock_ev <= 0 || lock_ev > UINT32_MAX) {
        neva_log_err("named: lock creation failed");
        sys_exit(1);
    }
    g_dyn_lock = (uint32_t)lock_ev;
    memset(g_static_hash, NAMED_HASH_EMPTY, sizeof(g_static_hash));
    memset(g_dyn_hash, NAMED_HASH_EMPTY, sizeof(g_dyn_hash));

    static const char* const port_names[3] = {
        "public.port", "system.port", "admin.port",
    };
    static const NevaNamedView views[3] = {
        NEVA_NAMED_VIEW_PUBLIC,
        NEVA_NAMED_VIEW_SYSTEM,
        NEVA_NAMED_VIEW_ADMIN,
    };

    uint32_t bindings[3] = { 0 };
    for (uint32_t i = 0; i < 3U; i++) {
        bindings[i] = bind_view(port_names[i]);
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

    // Spawn dedicated blocking workers for SYSTEM and ADMIN views (each uses
    // its kernel-isolated per-thread IPC window in invocation.arg0; SILT-H36).
    static NamedViewWorker workers[2];
    _Alignas(16) static uint8_t worker_stacks[2][8192];
    for (uint32_t i = 0; i < 2U; i++) {
        workers[i].binding = bindings[i + 1U];
        workers[i].view = views[i + 1U];
        NevaThreadCreateV1 req = {
            .magic = NEVA_THREAD_CREATE_MAGIC,
            .version = NEVA_THREAD_CREATE_VERSION,
            .size = sizeof(req),
            .entry = (uint64_t)(uintptr_t)named_view_worker_entry,
            .stack = (uint64_t)(uintptr_t)(worker_stacks[i]
                                           + sizeof(worker_stacks[i])),
            .arg = (uint64_t)(uintptr_t)&workers[i],
        };
        if (sys_thread_create(&req) <= 0) {
            neva_log_err("named: worker thread creation failed");
            sys_exit(1);
        }
    }

    neva_log_ok("NAMED_READY: PASS");
    notify_ready();

    // Main thread serves PUBLIC view directly in blocking sys_service_recv.
    // Check watchdog on every iteration so continuous PUBLIC traffic cannot
    // starve initd's 30 s watchdog heartbeat.
    for (;;) {
        uint64_t next_wd_ms = g_last_watchdog_ms + NAMED_WATCHDOG_INTERVAL_MS;
        uint64_t deadline_ns = g_control_handle
            ? next_wd_ms * 1000000ULL : NEVA_DEADLINE_INFINITE;
        NevaServiceInvocation inv = sys_service_recv(bindings[0], deadline_ns);
        if (inv.status == NEVA_STATUS_OK) {
            serve_invocation(bindings[0], views[0], &inv);
        }
        if (g_control_handle) {
            uint64_t now_ms = sys_rpc(g_system_handle, SYSTEM_RPC_UPTIME, 0, 0);
            maybe_send_watchdog(now_ms);
        }
    }
}
