#include "ttyd_internal.h"

static int foreground_contains(const TtyState* tty, uint32_t pid) {
    if (!tty->foreground_group || !tty->foreground_generation) return 0;
    return (NevaStatus)(int64_t)sys_rpc(
        tty->foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
        pid, tty->foreground_generation) == NEVA_STATUS_OK;
}

static NevaStatus background_access(const NevaServiceInvocation* call, int foreground, int sig) {
    if (foreground) return NEVA_STATUS_OK;
    if (!call->handle) return NEVA_STATUS_ACCESS_DENIED;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(call->handle,
        PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED, ttyd_caller_tgid(call), (uint64_t)sig);
    // Suppression must not stop peers or leave a pending signal in the caller.
    if (status == NEVA_STATUS_WOULD_BLOCK) {
        return sig == SIGTTIN ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_OK;
    }
    if (status == NEVA_STATUS_OK) {
        return sig == SIGTTIN ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_INTERRUPTED;
    }
    return status;
}

static int caller_outside_controlling_session(const TtyState* tty,
                                               const NevaServiceInvocation* call) {
    if (!call->handle || !tty->session_id) return 0;
    NevaProcessGroupInfoV1 group;
    return (NevaStatus)(int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_QUERY,
               (uintptr_t)&group, sizeof(group)) == NEVA_STATUS_OK
        && (NevaStatus)(int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
               ttyd_caller_tgid(call), group.generation) == NEVA_STATUS_OK
        && group.session_id != tty->session_id;
}

static int slave_is_foreground(const TtyState* tty,
                               const NevaServiceInvocation* call) {
    // A retained terminal descriptor survives setsid, but is no longer this
    // caller's controlling terminal. On UART, deny cross-session bypass to
    // prevent keystroke sniffing across sessions (SC-SEC-09).
    return !tty->foreground_group
        || foreground_contains(tty, ttyd_caller_tgid(call))
        || (!tty->uart && caller_outside_controlling_session(tty, call));
}

void ttyd_serve_slave(const NevaServiceInvocation* call) {
    TtyState* tty = ttyd_for_invocation(call, 0);
    if (!tty) {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_STALE, 0);
        return;
    }
    // A restarted UART has no owner until sessiond restores its retained
    // authority. Do not temporarily grant input/output to every session job.
    if (tty->uart && !tty->foreground_group
        && (call->method == PTY_SLAVE_RPC_READ || call->method == PTY_SLAVE_RPC_WRITE
            || call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES
            || call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES_V2)) {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
        return;
    }
    if (call->method == PTY_SLAVE_RPC_GET_METADATA) {
        ttyd_reply_metadata(call, tty, 0);
    } else if (call->method == PTY_SLAVE_RPC_QUERY) {
        if (call->arg0 == NEVA_TTY_QUERY_READINESS) {
            uint64_t ready = 0;
            if (tty->input.count > 0 || tty->eof_pending) ready |= NEVA_TTY_READY_READABLE;
            if (!tty->hung_up && ttyd_output_count(tty) < ttyd_output_capacity(tty)) {
                ready |= NEVA_TTY_READY_WRITABLE;
            }
            if (tty->hung_up) ready |= NEVA_TTY_READY_HUNG_UP;
            (void)sys_service_reply(g_binding, call->invocation, ready, 0);
        } else {
            uint64_t packed = ((uint64_t)tty->flags << 32)
                | (tty->hung_up ? NEVA_TTY_STATE_HUNG_UP : 0)
                | (tty->uart ? NEVA_TTY_STATE_UART : 0)
                | (tty->foreground_group ? NEVA_TTY_STATE_FOREGROUND : 0);
            (void)sys_service_reply(g_binding, call->invocation, packed, 0);
        }
    } else if (call->method == PTY_SLAVE_RPC_READ) {
        // The service invocation supplies the kernel-authenticated caller PID,
        // but only the caller's transferred ProcessGroup capability authorizes
        // stopping the complete background job.
        int foreground = tty->hung_up ? 1 : slave_is_foreground(tty, call);
        NevaStatus background_signal = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : background_access(call, foreground, SIGTTIN);
        int64_t result;
        if (call->payload_length > 0) {
            // SILT-C18: Batched slave read into caller IPC payload buffer.
            uint32_t cap = call->payload_length > NEVA_SERVICE_PAYLOAD_MAX
                ? NEVA_SERVICE_PAYLOAD_MAX : call->payload_length;
            uint8_t* dst = (uint8_t*)(uintptr_t)call->arg0;
            uint8_t record_end = 0;
            uint8_t is_eof = 0;
            if (tty->hung_up) {
                if (tty_owner(tty)->posix) {
                    uint32_t got = ttyd_input_pop_bulk(
                        tty, dst, cap, &record_end, &is_eof);
                    result = (int64_t)got;
                    if (got > 0 && record_end && call->arg1 == 1U) {
                        result |= NEVA_TTY_READ_RECORD_END;
                    }
                } else {
                    result = NEVA_STATUS_PEER_CLOSED;
                }
            } else if (!foreground) {
                result = background_signal != NEVA_STATUS_OK
                    ? background_signal : NEVA_STATUS_ACCESS_DENIED;
            } else {
                uint32_t got = ttyd_input_pop_bulk(
                    tty, dst, cap, &record_end, &is_eof);
                if (got > 0) {
                    result = (int64_t)got;
                    if (record_end && call->arg1 == 1U) {
                        result |= NEVA_TTY_READ_RECORD_END;
                    }
                } else if (is_eof) {
                    result = 0;
                } else if (tty->eof_pending) {
                    tty->eof_pending = 0;
                    result = 0;
                } else {
                    result = NEVA_STATUS_WOULD_BLOCK;
                }
            }
        } else {
            uint8_t byte;
            uint8_t kind = tty_owner(tty)->input_kind[tty->input.head];
            result = tty->hung_up && tty_owner(tty)->posix
                ? ttyd_input_pop(tty, &byte) == 0 ? (int64_t)NEVA_TTY_BYTE_ENCODE(byte) : 0
                : tty->hung_up ? NEVA_STATUS_PEER_CLOSED
                : !foreground && background_signal != NEVA_STATUS_OK
                ? background_signal
                : !foreground ? NEVA_STATUS_ACCESS_DENIED
                : ttyd_input_pop(tty, &byte) == 0 ? (int64_t)NEVA_TTY_BYTE_ENCODE(byte)
                : tty->eof_pending ? 0 : NEVA_STATUS_WOULD_BLOCK;
            if (result > 0) {
                if (kind == 2) result = 0;
                else if (kind == 1 && call->arg0 == 1) result |= NEVA_TTY_READ_RECORD_END;
            }
            if (result == 0 && tty->eof_pending) tty->eof_pending = 0;
        }
        if (result >= 0) tty_state_changed(tty);
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)result, 0);
    } else if (call->method == PTY_SLAVE_RPC_WRITE) {
        // PERF-SILT-07: Only query foreground group when TOSTOP is enabled.
        int stopped_write = !tty->hung_up
            && (tty->flags & NEVA_TTY_FLAG_TOSTOP) != 0
            && !slave_is_foreground(tty, call);
        NevaStatus background_signal = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : background_access(call, !stopped_write, SIGTTOU);
        NevaStatus status = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : background_signal != NEVA_STATUS_OK ? background_signal
            : call->payload_length == 0 ? NEVA_STATUS_INVALID_ARGUMENT
            : ttyd_write_output(
                  tty, (const uint8_t*)(uintptr_t)USER_IPCBUF_BASE,
                  call->payload_length);
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_DUP_STATE_EVENT) {
        ttyd_reply_state_event(call, tty);
    } else if (call->method == PTY_SLAVE_RPC_GET_ATTRIBUTES) {
        uint64_t controls = tty->attributes.erase
            | ((uint64_t)tty->attributes.kill << 8)
            | ((uint64_t)tty->attributes.eof << 16)
            | ((uint64_t)tty->attributes.intr << 24)
            | ((uint64_t)tty->attributes.susp << 32)
            | ((uint64_t)tty_owner(tty)->quit << 40);
        (void)sys_service_reply(g_binding, call->invocation,
            call->arg0 == 3 ? tty_owner(tty)->input_flags
                : call->arg0 == 2 ? tty_owner(tty)->minimum | ((uint64_t)tty_owner(tty)->timeout_deciseconds << 8)
                : call->arg0 == 1 ? controls : tty->flags, 0);
    } else if (call->method == PTY_SLAVE_RPC_GET_FOREGROUND) {
        NevaProcessGroupInfoV1 info;
        NevaStatus status = tty->foreground_group ? (NevaStatus)(int64_t)sys_rpc(
            tty->foreground_group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) : NEVA_STATUS_NOT_FOUND;
        (void)sys_service_reply(g_binding, call->invocation,
            status == NEVA_STATUS_OK ? info.leader_process_id : (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_GET_FOREGROUND_INFO) {
        NevaStatus status = call->payload_length != sizeof(NevaProcessGroupInfoV1)
            || call->handle || call->second_handle ? NEVA_STATUS_INVALID_ARGUMENT
            : !tty->foreground_group ? NEVA_STATUS_NOT_FOUND
            : (NevaStatus)(int64_t)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_QUERY,
                  USER_IPCBUF_BASE, sizeof(NevaProcessGroupInfoV1));
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_DRAIN || call->method == PTY_SLAVE_RPC_FLUSH) {
        int foreground = slave_is_foreground(tty, call);
        NevaStatus status = background_access(call, foreground, SIGTTOU);
        if (status == NEVA_STATUS_OK && call->method == PTY_SLAVE_RPC_DRAIN) {
            if (call->arg0 || call->arg1 || call->payload_length) status = NEVA_STATUS_INVALID_ARGUMENT;
            else if (ttyd_output_count(tty) > 0) status = NEVA_STATUS_WOULD_BLOCK;
        } else if (status == NEVA_STATUS_OK) {
            if (call->arg0 < NEVA_TTY_FLUSH_INPUT || call->arg0 > NEVA_TTY_FLUSH_BOTH
                || call->arg1 || call->payload_length) status = NEVA_STATUS_INVALID_ARGUMENT;
            else {
                if (call->arg0 & NEVA_TTY_FLUSH_INPUT) {
                    tty->input.head = tty->input.count = tty->edit_length = tty->eof_pending = 0;
                }
                if (call->arg0 & NEVA_TTY_FLUSH_OUTPUT) ttyd_output_clear(tty);
                tty_state_changed(tty);
            }
        }
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES
               || call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES_V2) {
        int extended = call->method == PTY_SLAVE_RPC_SET_ATTRIBUTES_V2;
        NevaTtyAttributesV1* attributes =
            (NevaTtyAttributesV1*)(uintptr_t)USER_IPCBUF_BASE;
        uint32_t expected_size = extended ? sizeof(NevaTtyAttributesV2) : sizeof(*attributes);
        NevaStatus status = call->payload_length != expected_size
                || call->arg1 > 2
                || attributes->magic != NEVA_TTY_ATTRIBUTES_MAGIC
                || attributes->version != (extended ? 2U : NEVA_TTY_ABI_VERSION)
                || attributes->size != expected_size
                || (attributes->flags & ~NEVA_TTY_FLAGS_MASK) != 0
                || attributes->reserved0[0] || attributes->reserved0[1] || attributes->reserved0[2]
                || attributes->reserved[0] != 0
                || attributes->reserved[1] != 0
            ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK && extended) {
            const NevaTtyAttributesV2* v2 = (const NevaTtyAttributesV2*)attributes;
            if (v2->input_flags & ~NEVA_TTY_INPUT_FLAGS_MASK) status = NEVA_STATUS_INVALID_ARGUMENT;
            for (uint32_t i = 0; i < sizeof(v2->reserved); i++) {
                if (v2->reserved[i]) status = NEVA_STATUS_INVALID_ARGUMENT;
            }
        }
        if (status == NEVA_STATUS_OK) {
            int foreground = tty->hung_up ? 1 : slave_is_foreground(tty, call);
            status = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
                : background_access(call, foreground, SIGTTOU);
        }
        if (status == NEVA_STATUS_OK && call->arg1 && ttyd_output_count(tty)) {
            status = NEVA_STATUS_WOULD_BLOCK;
        }
        if (status == NEVA_STATUS_OK) {
            if (call->arg1 == 2) tty->input.head = tty->input.count = tty->edit_length = tty->eof_pending = 0;
            tty_owner(tty)->extended = extended;
            if (extended) {
                NevaTtyAttributesV2* v2 = (NevaTtyAttributesV2*)attributes;
                tty_owner(tty)->minimum = v2->minimum;
                tty_owner(tty)->timeout_deciseconds = v2->timeout_deciseconds;
                tty_owner(tty)->quit = v2->quit;
                tty_owner(tty)->input_flags = v2->input_flags;
            }
            tty->attributes = *attributes;
            tty->flags = attributes->flags;
            tty_state_changed(tty);
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_GET_WINDOW) {
        uint64_t packed = ((uint64_t)tty->rows << 32) | tty->columns;
        (void)sys_service_reply(g_binding, call->invocation, packed, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_WINDOW) {
        uint32_t rows = (uint32_t)(call->arg0 >> 32);
        uint32_t columns = (uint32_t)call->arg0;
        NevaStatus status = tty->hung_up ? NEVA_STATUS_PEER_CLOSED
            : (call->payload_length != 0 || call->arg1 != 0
               || rows == 0 || columns == 0
               || rows > UINT16_MAX || columns > UINT16_MAX)
                ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK) {
            int changed = (tty->rows != rows || tty->columns != columns);
            tty->rows = rows;
            tty->columns = columns;
            if (changed) {
                ttyd_signal_foreground(tty, SIGWINCH);
            }
            tty_state_changed(tty);
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_FOREGROUND_CLIENT) {
        NevaProcessGroupInfoV1 own, target;
        const NevaTtyForegroundClientV1* request = (const void*)(uintptr_t)USER_IPCBUF_BASE;
        NevaStatus status = ttyd_caller_group(call, &own);
        if (status == NEVA_STATUS_OK) status = call->second_handle && call->payload_length == sizeof(*request)
            && request->magic == NEVA_TTY_CONTROL_MAGIC && request->version == NEVA_TTY_ABI_VERSION
            && request->size == sizeof(*request) && !request->reserved && !call->arg1
            ? (NevaStatus)(int64_t)sys_rpc(call->second_handle, PROCESS_GROUP_RPC_QUERY,
                (uintptr_t)&target, sizeof(target)) : NEVA_STATUS_INVALID_ARGUMENT;
        if (status == NEVA_STATUS_OK && (tty->hung_up || !target.member_count
            || own.session_id != tty->session_id
            || own.job_control_id != tty_owner(tty)->job_control_id
            || target.session_id != own.session_id || target.job_control_id != own.job_control_id
            || target.generation != request->target_generation || target.session_id != request->session_id)) {
            status = NEVA_STATUS_ACCESS_DENIED;
        }
        if (status == NEVA_STATUS_OK) {
            int foreground = slave_is_foreground(tty, call);
            status = background_access(call, foreground, SIGTTOU);
        }
        uint32_t retained = status == NEVA_STATUS_OK ? sys_handle_dup(call->second_handle,
            HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_SIGNAL) : 0;
        if (status == NEVA_STATUS_OK && !retained) status = NEVA_STATUS_NO_MEMORY;
        if (status == NEVA_STATUS_OK) {
            if (tty->foreground_group) (void)sys_handle_close(tty->foreground_group);
            tty->foreground_group = retained;
            tty->foreground_generation = target.generation;
            tty_state_changed(tty);
        }
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_SLAVE_RPC_SET_FOREGROUND) {
        NevaTtyForegroundV1* foreground_request =
            (NevaTtyForegroundV1*)(uintptr_t)USER_IPCBUF_BASE;
        NevaStatus status = call->payload_length != sizeof(*foreground_request)
                || !call->handle
                || foreground_request->magic != NEVA_TTY_CONTROL_MAGIC
                || foreground_request->version != NEVA_TTY_ABI_VERSION
                || foreground_request->size != sizeof(*foreground_request)
                || foreground_request->process_group_handle == 0
                || foreground_request->expected_group_generation == 0
                || foreground_request->session_id == 0
                || foreground_request->reserved != 0
            ? NEVA_STATUS_INVALID_ARGUMENT
            : (NevaStatus)(int64_t)sys_rpc(
                  call->handle,
                  PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY,
                  foreground_request->expected_group_generation,
                  foreground_request->session_id);
        uint32_t durable_group = status == NEVA_STATUS_OK
            ? sys_handle_dup(call->handle,
                             HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT)
            : NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK && !durable_group) {
            durable_group = sys_handle_dup(call->handle, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL);
        }
        if (status == NEVA_STATUS_OK && !durable_group) {
            status = NEVA_STATUS_NO_MEMORY;
        }
        uint32_t leader = 0;
        NevaProcessGroupInfoV1 target;
        if (status == NEVA_STATUS_OK) status = (NevaStatus)(int64_t)sys_rpc(call->handle,
            PROCESS_GROUP_RPC_QUERY, (uintptr_t)&target, sizeof(target));
        if (tty->uart) ttyd_check_uart_leader();
        if (status == NEVA_STATUS_OK && !tty_owner(tty)->session_leader) {
            int64_t result = (int64_t)sys_rpc(call->handle, PROCESS_GROUP_RPC_DUP_SESSION_LEADER, 0, 0);
            if (result > 0 && result <= UINT32_MAX) leader = (uint32_t)result;
            else status = (NevaStatus)result;
        }
        if (status == NEVA_STATUS_OK) {
            if (leader) ttyd_attach_session_leader(tty_owner(tty), leader);
            tty_owner(tty)->job_control_id = target.job_control_id;
            if (tty->foreground_group) {
                (void)sys_handle_close(tty->foreground_group);
            }
            tty->foreground_group = durable_group;
            tty->foreground_generation =
                foreground_request->expected_group_generation;
            tty->session_id = foreground_request->session_id;
            tty_state_changed(tty);
        } else {
            if (durable_group) (void)sys_handle_close(durable_group);
            if (leader) (void)sys_handle_close(leader);
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
        return;
    } else if (call->method == PTY_SLAVE_RPC_HANGUP) {
        ttyd_hangup(tty);
        (void)sys_service_reply(g_binding, call->invocation,
                                NEVA_STATUS_OK, 0);
    } else if (call->method == PTY_SLAVE_RPC_QUERY_STATS) {
        (void)sys_service_reply(
            g_binding, call->invocation,
            NEVA_TTY_STATS_PACK(tty->input_queue_rejects,
                                tty->output_queue_rejects), 0);
    } else {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
    }
}

