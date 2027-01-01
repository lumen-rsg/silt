#include "ttyd_internal.h"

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

void ttyd_audit_log(int warn, const char* event, uint32_t pid, uint32_t uid,
                    uint64_t terminal_id, const char* status) {
    uint64_t ts_ms = g_system ? uptime_ms() : 0ULL;
    char line[224];
    size_t pos = 0;
    line[0] = '\0';
    pos = audit_append_str(line, sizeof(line), pos, "AUDIT: ts_ms=");
    pos = audit_append_u64(line, sizeof(line), pos, ts_ms);
    pos = audit_append_str(line, sizeof(line), pos, " svc=ttyd event=");
    pos = audit_append_str(line, sizeof(line), pos, event);
    pos = audit_append_str(line, sizeof(line), pos, " pid=");
    pos = audit_append_u64(line, sizeof(line), pos, pid);
    pos = audit_append_str(line, sizeof(line), pos, " uid=");
    pos = audit_append_u64(line, sizeof(line), pos, uid);
    pos = audit_append_str(line, sizeof(line), pos, " term=");
    pos = audit_append_u64(line, sizeof(line), pos, terminal_id);
    pos = audit_append_str(line, sizeof(line), pos, " status=");
    pos = audit_append_str(line, sizeof(line), pos, status);
    if (warn) neva_log_warn(line);
    else neva_log_info(line);
}

// O(1) terminal_id lookup using slot encoded in bits [15:1] (PERF-03).
static TtyState* lookup_pair_slave_id(uint64_t slave_id) {
    if ((slave_id & 1ULL) == 0ULL || slave_id == TTY_UART_OBJECT_ID
        || slave_id >= TTY_UART_CLIENT_EPOCH_BASE) {
        return NULL;
    }
    uint32_t slot = (uint32_t)((slave_id >> 1) & 0x7FFFU);
    if (slot >= NEVA_TTY_MAX_PAIRS) return NULL;
    if (!g_pairs[slot].active || g_pairs[slot].terminal_id != slave_id) {
        return NULL;
    }
    return &g_pairs[slot];
}

TtyState* ttyd_for_invocation(const NevaServiceInvocation* call,
                              int master) {
    if (!call) return NULL;
    if (!master && call->object_type == NEVA_OBJECT_TYPE_PTY_SLAVE) {
        if (call->object_id == TTY_UART_OBJECT_ID
            || call->object_id == (TTY_UART_CLIENT_EPOCH_BASE | g_uart_epoch)) {
            return &g_uart;
        }
        if (call->object_id >= TTY_UART_CLIENT_EPOCH_BASE) {
            return NULL;
        }
    }
    uint64_t slave_id = master ? (call->object_id + 1ULL) : call->object_id;
    return lookup_pair_slave_id(slave_id);
}

static uint32_t mint_remote(uint32_t type, uint64_t interface_id,
                            uint64_t object_id, uint32_t methods) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .object_type = type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t result = (int64_t)sys_rpc(
        g_port, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

uint32_t ttyd_mint_slave(uint64_t object_id, int client, uint32_t access) {
    uint32_t methods = 0;
    for (uint32_t method = PTY_SLAVE_RPC_QUERY;
         method <= PTY_SLAVE_RPC_SET_WINDOW; method++) {
        methods |= neva_tty_method_mask(method);
    }
    if (client) methods &= ~(neva_tty_method_mask(PTY_SLAVE_RPC_SET_FOREGROUND)
        | neva_tty_method_mask(PTY_SLAVE_RPC_HANGUP));
    if (client && (access & (NEVA_TTY_OPEN_READ | NEVA_TTY_OPEN_WRITE))) {
        if (!(access & NEVA_TTY_OPEN_READ)) methods &= ~neva_tty_method_mask(PTY_SLAVE_RPC_READ);
        if (!(access & NEVA_TTY_OPEN_WRITE)) methods &= ~neva_tty_method_mask(PTY_SLAVE_RPC_WRITE);
    }
    return mint_remote(NEVA_OBJECT_TYPE_PTY_SLAVE,
                       NEVA_PTY_SLAVE_INTERFACE_ID, object_id, methods);
}

uint32_t ttyd_mint_master(uint64_t object_id) {
    uint32_t methods = 0;
    for (uint32_t method = PTY_MASTER_RPC_QUERY;
         method <= PTY_MASTER_RPC_GET_METADATA; method++) {
        methods |= neva_tty_method_mask(method);
    }
    return mint_remote(NEVA_OBJECT_TYPE_PTY_MASTER,
                       NEVA_PTY_MASTER_INTERFACE_ID, object_id, methods);
}

NevaStatus ttyd_reply_handle(const NevaServiceInvocation* call, uint32_t handle) {
    if (!handle) {
        (void)sys_service_reply(
            g_binding, call->invocation,
            (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
        return NEVA_STATUS_NO_MEMORY;
    }
    NevaStatus status = sys_service_reply(
        g_binding, call->invocation, NEVA_STATUS_OK, handle);
    if (status != NEVA_STATUS_OK) (void)sys_handle_close(handle);
    return status;
}

void ttyd_reply_state_event(const NevaServiceInvocation* call, TtyState* tty) {
    // SILT-H41: Return dedicated lifecycle-only ByteStream reader to sessiond
    // so it wakes exclusively on ttyd death without stealing input tokens.
    if (call->method == PTY_SLAVE_RPC_DUP_STATE_EVENT
        && call->arg0 == NEVA_TTY_EVENT_LIFECYCLE && g_peer_reader) {
        uint32_t dup_stream = sys_handle_dup(
            g_peer_reader,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
        ttyd_reply_handle(call, dup_stream);
        return;
    }
    uint32_t ev = (tty && !tty->uart && tty_owner(tty)->state_event)
        ? tty_owner(tty)->state_event : g_state_event;
    uint32_t duplicate = sys_handle_dup(
        ev, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
    ttyd_reply_handle(call, duplicate);
}

void ttyd_reply_metadata(const NevaServiceInvocation* call, TtyState* tty, int master) {
    NevaStatus status = !tty || !tty->active ? NEVA_STATUS_NOT_FOUND
        : call->payload_length != sizeof(NevaTtyMetadataV1)
            || (call->method != TTY_CONTROLLER_RPC_STAT_SLAVE && call->arg1)
        ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
    if (status == NEVA_STATUS_OK) {
        TtyOwnership* owner = tty_owner(tty);
        NevaTtyMetadataV1* metadata = (void*)(uintptr_t)USER_IPCBUF_BASE;
        *metadata = (NevaTtyMetadataV1){
            .terminal_id = tty->terminal_id - (master ? 1U : 0U),
            .uid = owner->owner_uid,
            .gid = 0,
            .mode = tty->uart ? 0600 : 0600,
        };
    }
    (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
}

NevaStatus ttyd_caller_group(const NevaServiceInvocation* call, NevaProcessGroupInfoV1* info) {
    if (!call->handle) return NEVA_STATUS_ACCESS_DENIED;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_QUERY,
        (uintptr_t)info, sizeof(*info));
    return status == NEVA_STATUS_OK ? (NevaStatus)(int64_t)sys_rpc(call->handle,
        PROCESS_GROUP_RPC_CONTAINS_PROCESS, ttyd_caller_tgid(call), info->generation) : status;
}

NevaStatus ttyd_caller_identity(const NevaServiceInvocation* call, NevaProcessInfoV1* info) {
    NevaProcessGroupInfoV1 group;
    NevaStatus status = ttyd_caller_group(call, &group);
    int64_t process = status == NEVA_STATUS_OK ? (int64_t)sys_rpc(call->handle,
        PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS, ttyd_caller_tgid(call), 0) : status;
    if (process <= 0 || process > UINT32_MAX) return (NevaStatus)process;
    status = (NevaStatus)(int64_t)sys_rpc((uint32_t)process, PROCESS_RPC_QUERY,
        (uintptr_t)info, sizeof(*info));
    (void)sys_handle_close((uint32_t)process);
    return status;
}

static TtyState* controlling_terminal(const NevaProcessGroupInfoV1* group) {
    if (!g_uart.hung_up && g_uart.session_id == group->session_id
        && g_uart_owner.job_control_id == group->job_control_id) return &g_uart;
    for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
        if (g_pairs[i].active && !g_pairs[i].hung_up && g_pairs[i].session_id == group->session_id
            && g_pair_owners[i].job_control_id == group->job_control_id) return &g_pairs[i];
    }
    return NULL;
}

static void open_posix_slave(const NevaServiceInvocation* call, TtyState* tty, uint32_t open_flags) {
    NevaProcessGroupInfoV1 own;
    NevaStatus status = ttyd_caller_group(call, &own);
    // PERF-SILT-14: Use kernel-authenticated call->caller_euid instead of
    // 5 redundant syscalls in ttyd_caller_identity().
    TtyOwnership* owner = tty ? tty_owner(tty) : NULL;
    if (status == NEVA_STATUS_OK && (!tty || tty->hung_up)) status = NEVA_STATUS_NOT_FOUND;
    if (status == NEVA_STATUS_OK && tty != &g_uart
        && (!owner->granted || !owner->unlocked
            || (call->caller_euid != 0U && call->caller_euid != owner->owner_uid))) {
        ttyd_audit_log(1, "open_slave", call->caller_pid, call->caller_euid,
                       tty->terminal_id, "deny");
        status = NEVA_STATUS_ACCESS_DENIED;
    }
    uint32_t leader = 0, foreground = 0;
    if (status == NEVA_STATUS_OK && !(open_flags & NEVA_TTY_OPEN_NOCTTY)
        && !tty->session_id && !controlling_terminal(&own)) {
        int64_t handle = (int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_DUP_SESSION_LEADER, 0, 0);
        NevaProcessInfoV1 leader_info;
        if (handle > 0 && handle <= UINT32_MAX) {
            leader = (uint32_t)handle;
            status = (NevaStatus)(int64_t)sys_rpc(leader, PROCESS_RPC_QUERY,
                (uintptr_t)&leader_info, sizeof(leader_info));
            if (status == NEVA_STATUS_OK && leader_info.process_id != ttyd_caller_tgid(call)) {
                (void)sys_handle_close(leader); leader = 0;
            }
            if (status == NEVA_STATUS_OK && leader) {
                foreground = sys_handle_dup(call->handle,
                    HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_SIGNAL);
                if (!foreground) status = NEVA_STATUS_NO_MEMORY;
            }
        } else if (handle == NEVA_STATUS_NO_MEMORY) status = NEVA_STATUS_NO_MEMORY;
    }
    uint32_t slave = status == NEVA_STATUS_OK ? ttyd_mint_slave(tty->terminal_id, 1, open_flags) : 0;
    if (status == NEVA_STATUS_OK && !slave) status = NEVA_STATUS_NO_MEMORY;
    if (status == NEVA_STATUS_OK) {
        status = ttyd_reply_handle(call, slave);
        if (status == NEVA_STATUS_OK) {
            owner->slave_opened = 1;
            // All preparation can fail; association publication after successful
            // handle delivery cannot. The next request sees this complete state.
            if (leader) {
                ttyd_attach_session_leader(owner, leader);
                leader = 0;
                owner->job_control_id = own.job_control_id;
                tty->session_id = own.session_id;
                tty->foreground_group = foreground; foreground = 0;
                tty->foreground_generation = own.generation;
                tty_state_changed(tty);
            }
        }
    } else {
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    }
    if (leader) (void)sys_handle_close(leader);
    if (foreground) (void)sys_handle_close(foreground);
}

void ttyd_serve_controller(const NevaServiceInvocation* call) {
    if (call->method == TTY_CONTROLLER_RPC_DUP_CLIENT) {
        uint32_t methods = neva_tty_method_mask(TTY_CONTROLLER_RPC_QUERY)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_CREATE_PTY)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_OPEN_SLAVE)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_OPEN_CONTROLLING)
            | neva_tty_method_mask(TTY_CONTROLLER_RPC_STAT_SLAVE);
        ttyd_reply_handle(call, mint_remote(NEVA_OBJECT_TYPE_TTY_CONTROLLER,
            NEVA_TTY_CONTROLLER_INTERFACE_ID, TTY_CLIENT_CONTROLLER_ID, methods));
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_OPEN_SLAVE
        || call->method == TTY_CONTROLLER_RPC_OPEN_CONTROLLING
        || call->method == TTY_CONTROLLER_RPC_STAT_SLAVE) {
        TtyState* tty = NULL;
        if (call->method == TTY_CONTROLLER_RPC_OPEN_CONTROLLING) {
            NevaProcessGroupInfoV1 own;
            if (ttyd_caller_group(call, &own) == NEVA_STATUS_OK) tty = controlling_terminal(&own);
        } else {
            uint64_t target_id = call->method == TTY_CONTROLLER_RPC_STAT_SLAVE
                ? call->arg1 : call->arg0;
            TtyState* candidate = lookup_pair_slave_id(target_id);
            if (candidate && tty_owner(candidate)->posix) tty = candidate;
        }
        if (call->method == TTY_CONTROLLER_RPC_STAT_SLAVE) {
            // SC-SEC-09: Require owner UID or root on STAT_SLAVE.
            if (tty && call->caller_euid != 0U
                && tty_owner(tty)->owner_uid != call->caller_euid) {
                ttyd_audit_log(1, "stat_slave", call->caller_pid,
                               call->caller_euid, tty->terminal_id, "deny");
                (void)sys_service_reply(
                    g_binding, call->invocation,
                    (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            } else {
                ttyd_reply_metadata(call, tty, 0);
            }
        } else if (call->payload_length || call->second_handle || (call->arg1 & ~NEVA_TTY_OPEN_FLAGS_MASK)) {
            (void)sys_service_reply(g_binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
        } else open_posix_slave(call, tty, (uint32_t)call->arg1);
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_QUERY) {
        (void)sys_service_reply(g_binding, call->invocation,
                                NEVA_TTY_MAX_PAIRS, 0);
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_OPEN_UART) {
        if (call->arg0 > NEVA_TTY_OPEN_CLIENT || call->arg1 || call->payload_length
            || call->handle || call->second_handle) {
            (void)sys_service_reply(g_binding, call->invocation,
                                    (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
        } else {
            ttyd_check_uart_leader();
            uint64_t uart_id = (call->arg0 == NEVA_TTY_OPEN_CLIENT)
                ? (TTY_UART_CLIENT_EPOCH_BASE | g_uart_epoch)
                : TTY_UART_OBJECT_ID;
            ttyd_reply_handle(call, ttyd_mint_slave(uart_id, call->arg0 == NEVA_TTY_OPEN_CLIENT, 0));
        }
        return;
    }
    if (call->method == TTY_CONTROLLER_RPC_CREATE_PTY) {
        // Reclaim closed PTY slots on demand before quota/limit checks.
        if (g_active_pair_count >= TTYD_MAX_PAIRS_PER_UID) {
            ttyd_expire_master_leases(uptime_ms());
        }
        NevaProcessInfoV1 identity = { 0 };
        NevaStatus status = call->arg0 == NEVA_TTY_CREATE_POSIX
            ? ttyd_caller_identity(call, &identity) : call->handle ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_OK;
        if ((call->object_id == TTY_CLIENT_CONTROLLER_ID && call->arg0 != NEVA_TTY_CREATE_POSIX)
            || call->arg0 > NEVA_TTY_CREATE_POSIX || call->arg1 || call->payload_length
            || call->second_handle) status = NEVA_STATUS_INVALID_ARGUMENT;
        if (status != NEVA_STATUS_OK) {
            (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
            return;
        }
        uint32_t owner_uid = call->arg0 == NEVA_TTY_CREATE_POSIX
            ? identity.uid : call->caller_euid;
        // SC-SEC-09: Enforce per-UID PTY quota for non-root callers.
        if (call->caller_euid != 0U) {
            uint32_t uid_pairs = 0;
            for (uint32_t j = 0; j < NEVA_TTY_MAX_PAIRS; j++) {
                if (g_pairs[j].active && g_pair_owners[j].owner_uid == owner_uid) {
                    uid_pairs++;
                }
            }
            if (uid_pairs >= TTYD_MAX_PAIRS_PER_UID) {
                ttyd_audit_log(1, "create_pty", call->caller_pid,
                               call->caller_euid, 0, "deny_quota");
                (void)sys_service_reply(
                    g_binding, call->invocation,
                    (uint64_t)(int64_t)NEVA_STATUS_QUOTA_EXCEEDED, 0);
                return;
            }
        }
        for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
            if (g_pairs[i].active) continue;
            int64_t ev = sys_event_create(0, UINT64_MAX);
            if (ev <= 0 || ev > UINT32_MAX) {
                (void)sys_service_reply(
                    g_binding, call->invocation,
                    (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
                return;
            }
            uint64_t terminal_id = ttyd_make_terminal_id(i, g_next_terminal_seq++);
            g_next_terminal_id = terminal_id + 2U;
            ttyd_init(&g_pairs[i], terminal_id, 0);
            g_pair_owners[i] = (TtyOwnership){ .posix = call->arg0 == NEVA_TTY_CREATE_POSIX,
                .owner_uid = owner_uid, .state_event = (uint32_t)ev,
                .minimum = 1, .quit = 0x1c,
                .input_flags = NEVA_TTY_INPUT_CR_TO_NL };
            if (g_pair_owners[i].posix) {
                g_pairs[i].flags |= NEVA_TTY_FLAG_ECHO_ERASE | NEVA_TTY_FLAG_ECHO_KILL
                    | NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR;
            }
            uint32_t master = ttyd_mint_master(terminal_id - 1U);
            if (!master || ttyd_reply_handle(call, master) != NEVA_STATUS_OK) {
                // SC-SEC-09: Roll back slot and event handle on mint/reply failure.
                (void)sys_handle_close((uint32_t)ev);
                memset(&g_pairs[i], 0, sizeof(g_pairs[i]));
                memset(&g_pair_owners[i], 0, sizeof(g_pair_owners[i]));
                if (!master) {
                    (void)sys_service_reply(
                        g_binding, call->invocation,
                        (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
                }
                return;
            }
            g_active_pair_count++;
            ttyd_audit_log(0, "create_pty", call->caller_pid,
                           call->caller_euid, terminal_id, "ok");
            return;
        }
        (void)sys_service_reply(
            g_binding, call->invocation,
            (uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED, 0);
        return;
    }
    (void)sys_service_reply(
        g_binding, call->invocation,
        (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
}

