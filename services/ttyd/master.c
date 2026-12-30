#include "ttyd_internal.h"

void ttyd_serve_master(const NevaServiceInvocation* call) {
    TtyState* tty = ttyd_for_invocation(call, 1);
    if (!tty) {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_STALE, 0);
        return;
    }
    if (call->method == PTY_MASTER_RPC_GET_METADATA) {
        ttyd_reply_metadata(call, tty, 1);
    } else if (call->method == PTY_MASTER_RPC_QUERY) {
        if (call->arg0 == NEVA_TTY_QUERY_READINESS) {
            TtyOwnership* owner = tty_owner(tty);
            int slave_closed = owner->posix && owner->slave_opened
                && sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE, tty->terminal_id,
                           NEVA_OBJECT_TYPE_PTY_SLAVE) == 0;
            uint64_t ready = 0;
            if (ttyd_output_count(tty) > 0) ready |= NEVA_TTY_READY_READABLE;
            if (!tty->hung_up && !slave_closed
                && tty->input.count < NEVA_TTY_INPUT_CAPACITY) {
                ready |= NEVA_TTY_READY_WRITABLE;
            }
            if (tty->hung_up || slave_closed) ready |= NEVA_TTY_READY_HUNG_UP;
            (void)sys_service_reply(g_binding, call->invocation, ready, 0);
        } else {
            uint32_t out_cnt = ttyd_output_count(tty);
            if (out_cnt > UINT16_MAX) out_cnt = UINT16_MAX;
            uint64_t packed = ((uint64_t)tty->rows << 48)
                | ((uint64_t)tty->columns << 32)
                | ((uint64_t)tty->input.count << 16) | out_cnt;
            (void)sys_service_reply(g_binding, call->invocation, packed, 0);
        }
    } else if (call->method == PTY_MASTER_RPC_GET_SLAVE_ID) {
        (void)sys_service_reply(g_binding, call->invocation, tty->terminal_id, 0);
    } else if (call->method == PTY_MASTER_RPC_GRANT || call->method == PTY_MASTER_RPC_UNLOCK) {
        TtyOwnership* owner = tty_owner(tty);
        NevaStatus status = !owner->posix || tty->hung_up ? NEVA_STATUS_BAD_STATE : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK && call->method == PTY_MASTER_RPC_GRANT) {
            NevaProcessInfoV1 identity;
            status = ttyd_caller_identity(call, &identity);
            if (status == NEVA_STATUS_OK) { owner->owner_uid = identity.uid; owner->granted = 1; }
        } else if (status == NEVA_STATUS_OK) owner->unlocked = 1;
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_MASTER_RPC_OPEN_SLAVE) {
        if (tty_owner(tty)->posix) {
            (void)sys_service_reply(g_binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        } else ttyd_reply_handle(call, ttyd_mint_slave(tty->terminal_id, 0, 0));
    } else if (call->method == PTY_MASTER_RPC_WRITE_INPUT) {
        const uint8_t* bytes = (const uint8_t*)(uintptr_t)USER_IPCBUF_BASE;
        int64_t result = NEVA_STATUS_INVALID_ARGUMENT;
        if (call->payload_length && tty_owner(tty)->posix) {
            uint32_t accepted = 0;
            NevaStatus status = NEVA_STATUS_OK;
            while (accepted < call->payload_length) {
                // Reserve the largest possible echo for this input byte.
                uint32_t echo = 4U;
                uint32_t out_avail = ttyd_output_capacity(tty) - ttyd_output_count(tty);
                if ((tty->flags & (NEVA_TTY_FLAG_ECHO | NEVA_TTY_FLAG_ECHO_NEWLINE))
                    && echo > out_avail) {
                    status = NEVA_STATUS_WOULD_BLOCK; break;
                }
                status = ttyd_input_byte(tty, bytes[accepted]);
                if (status != NEVA_STATUS_OK) break;
                accepted++;
            }
            result = accepted ? (int64_t)accepted : status;
        } else if (call->payload_length) result = ttyd_input(tty, bytes, call->payload_length);
        (void)sys_service_reply(g_binding, call->invocation, (uint64_t)result, 0);
    } else if (call->method == PTY_MASTER_RPC_READ_OUTPUT) {
        TtyOwnership* owner = tty_owner(tty);
        if (call->payload_length > 0) {
            uint32_t cap = call->payload_length > NEVA_SERVICE_PAYLOAD_MAX
                ? NEVA_SERVICE_PAYLOAD_MAX : call->payload_length;
            uint32_t got = ttyd_output_pop_bulk(
                tty, (uint8_t*)(uintptr_t)USER_IPCBUF_BASE, cap);
            int64_t result;
            if (got > 0) {
                tty_state_changed(tty);
                result = (int64_t)got;
            } else {
                int slave_closed = owner->posix && owner->slave_opened
                    && sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE, tty->terminal_id,
                               NEVA_OBJECT_TYPE_PTY_SLAVE) == 0;
                result = (tty->hung_up || slave_closed)
                    ? NEVA_STATUS_IO : NEVA_STATUS_WOULD_BLOCK;
            }
            (void)sys_service_reply(g_binding, call->invocation, (uint64_t)result, 0);
        } else {
            uint8_t byte = 0;
            int64_t result;
            if (ttyd_output_pop(tty, &byte) == 0) {
                tty_state_changed(tty);
                result = (int64_t)NEVA_TTY_BYTE_ENCODE(byte);
            } else {
                int slave_closed = owner->posix && owner->slave_opened
                    && sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE, tty->terminal_id,
                               NEVA_OBJECT_TYPE_PTY_SLAVE) == 0;
                result = (tty->hung_up || slave_closed)
                    ? NEVA_STATUS_IO : NEVA_STATUS_WOULD_BLOCK;
            }
            (void)sys_service_reply(g_binding, call->invocation, (uint64_t)result, 0);
        }
    } else if (call->method == PTY_MASTER_RPC_SET_WINDOW) {
        uint32_t rows = (uint32_t)(call->arg0 >> 32);
        uint32_t columns = (uint32_t)call->arg0;
        NevaStatus status = rows == 0 || columns == 0
                || rows > UINT16_MAX || columns > UINT16_MAX
            ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_OK;
        if (status == NEVA_STATUS_OK) {
            int changed = (tty->rows != rows || tty->columns != columns);
            tty->rows = rows;
            tty->columns = columns;
            // GAP-05: Notify foreground process group on terminal resize.
            if (changed) {
                ttyd_signal_foreground(tty, SIGWINCH);
            }
            tty_state_changed(tty);
        }
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)status, 0);
    } else if (call->method == PTY_MASTER_RPC_HANGUP) {
        ttyd_hangup(tty);
        (void)sys_service_reply(g_binding, call->invocation,
                                NEVA_STATUS_OK, 0);
    } else if (call->method == PTY_MASTER_RPC_HEARTBEAT) {
        tty->last_heartbeat_ms = uptime_ms();
        (void)sys_service_reply(g_binding, call->invocation,
                                tty->hung_up ? NEVA_STATUS_PEER_CLOSED
                                             : NEVA_STATUS_OK, 0);
    } else if (call->method == PTY_MASTER_RPC_DUP_STATE_EVENT) {
        ttyd_reply_state_event(call, tty);
    } else if (call->method == PTY_MASTER_RPC_QUERY_STATS) {
        (void)sys_service_reply(
            g_binding, call->invocation,
            NEVA_TTY_STATS_PACK(tty->input_queue_rejects,
                                tty->output_queue_rejects), 0);
    } else {
        (void)sys_service_reply(g_binding, call->invocation,
                                (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
    }
}

