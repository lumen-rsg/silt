#include "ttyd_internal.h"

static int input_push(TtyState* tty, uint8_t byte) {
    if (tty->input.count >= NEVA_TTY_INPUT_CAPACITY) {
        if (tty->input_queue_rejects != UINT32_MAX) {
            tty->input_queue_rejects++;
        }
        return -1;
    }
    uint16_t tail = (uint16_t)((tty->input.head + tty->input.count)
                               % NEVA_TTY_INPUT_CAPACITY);
    tty->input.bytes[tail] = byte;
    tty_owner(tty)->input_kind[tail] = 0;
    tty->input.count++;
    return 0;
}

int ttyd_input_pop(TtyState* tty, uint8_t* byte) {
    if (tty->input.count == 0) return -1;
    *byte = tty->input.bytes[tty->input.head];
    tty->input.head = (uint16_t)((tty->input.head + 1U)
                                 % NEVA_TTY_INPUT_CAPACITY);
    tty->input.count--;
    return 0;
}

static void output_push_bytes(TtyState* tty, const uint8_t* bytes,
                              uint32_t count) {
    if (count == 0) return;
    if (ttyd_uses_posix_out(tty)) {
        TtyOwnership* owner = tty_owner(tty);
        uint32_t tail = (owner->posix_output_head + owner->posix_output_count)
            % TTYD_POSIX_OUTPUT_CAPACITY;
        uint32_t first = TTYD_POSIX_OUTPUT_CAPACITY - tail;
        if (first > count) first = count;
        memcpy(owner->posix_output + tail, bytes, first);
        if (count > first) {
            memcpy(owner->posix_output, bytes + first, count - first);
        }
        owner->posix_output_count += count;
        return;
    }
    uint32_t tail = ((uint32_t)tty->output.head + (uint32_t)tty->output.count)
        % NEVA_TTY_OUTPUT_CAPACITY;
    uint32_t first = NEVA_TTY_OUTPUT_CAPACITY - tail;
    if (first > count) first = count;
    memcpy(tty->output.bytes + tail, bytes, first);
    if (count > first) {
        memcpy(tty->output.bytes, bytes + first, count - first);
    }
    tty->output.count = (uint16_t)(tty->output.count + count);
}

uint32_t ttyd_output_pop_bulk(TtyState* tty, uint8_t* dst, uint32_t max_count) {
    if (!tty || !dst || max_count == 0) return 0;
    if (ttyd_uses_posix_out(tty)) {
        TtyOwnership* owner = tty_owner(tty);
        uint32_t avail = owner->posix_output_count;
        uint32_t n = avail < max_count ? avail : max_count;
        if (n == 0) return 0;
        uint32_t first = TTYD_POSIX_OUTPUT_CAPACITY - owner->posix_output_head;
        if (first > n) first = n;
        memcpy(dst, owner->posix_output + owner->posix_output_head, first);
        if (n > first) {
            memcpy(dst + first, owner->posix_output, n - first);
        }
        owner->posix_output_head = (owner->posix_output_head + n)
            % TTYD_POSIX_OUTPUT_CAPACITY;
        owner->posix_output_count -= n;
        return n;
    }
    uint32_t avail = tty->output.count;
    uint32_t n = avail < max_count ? avail : max_count;
    if (n == 0) return 0;
    uint32_t first = NEVA_TTY_OUTPUT_CAPACITY - tty->output.head;
    if (first > n) first = n;
    memcpy(dst, tty->output.bytes + tty->output.head, first);
    if (n > first) {
        memcpy(dst + first, tty->output.bytes, n - first);
    }
    tty->output.head = (uint16_t)((tty->output.head + n)
                                  % NEVA_TTY_OUTPUT_CAPACITY);
    tty->output.count = (uint16_t)(tty->output.count - n);
    return n;
}

int ttyd_output_pop(TtyState* tty, uint8_t* byte) {
    return ttyd_output_pop_bulk(tty, byte, 1U) == 1U ? 0 : -1;
}

NevaStatus ttyd_write_output(TtyState* tty, const uint8_t* bytes,
                                   uint32_t count) {
    uint32_t max_write = ttyd_uses_posix_out(tty)
        ? TTYD_POSIX_WRITE_MAX : NEVA_TTY_IO_MAX;
    if (!tty || !bytes || count == 0 || count > max_write) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (tty->hung_up) return NEVA_STATUS_PEER_CLOSED;
    if (tty->uart) {
        // PRINT's bound includes its terminating NUL. Honor OPOST|ONLCR on
        // UART output when configured (GAP-05); embedded NULs use PUTC.
        int onlcr = (tty->flags & (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR))
            == (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR);
        char text[CONSOLE_RPC_TEXT_MAX];
        uint32_t sent = 0;
        while (sent < count) {
            if (bytes[sent] == 0) {
                if ((int64_t)sys_rpc(g_console, CONSOLE_RPC_PUTC, 0, 0) < 0) return NEVA_STATUS_IO;
                sent++;
                continue;
            }
            uint32_t length = 0;
            while (sent < count && bytes[sent] != 0) {
                if (onlcr && bytes[sent] == '\n') {
                    if (length + 2U >= sizeof(text)) break;
                    text[length++] = '\r';
                    text[length++] = '\n';
                    sent++;
                } else {
                    if (length + 1U >= sizeof(text)) break;
                    text[length++] = (char)bytes[sent++];
                }
            }
            text[length] = '\0';
            if ((int64_t)sys_rpc(g_console, CONSOLE_RPC_PRINT, (uintptr_t)text, 0) < 0)
                return NEVA_STATUS_IO;
        }
        return NEVA_STATUS_OK;
    }
    int onlcr = (tty->flags & (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR))
        == (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR);
    uint32_t cap = ttyd_output_capacity(tty);
    uint32_t cur = ttyd_output_count(tty);
    uint32_t expanded = count;
    if (onlcr) {
        for (uint32_t i = 0; i < count; i++) {
            if (bytes[i] == '\n') expanded++;
        }
    }
    if (expanded > cap) return NEVA_STATUS_INVALID_ARGUMENT;
    if (expanded > cap - cur) {
        if (tty->output_queue_rejects != UINT32_MAX) {
            tty->output_queue_rejects++;
        }
        return NEVA_STATUS_WOULD_BLOCK;
    }
    if (!onlcr) {
        output_push_bytes(tty, bytes, count);
    } else {
        uint32_t start = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (bytes[i] == '\n') {
                static const uint8_t cr = '\r';
                if (i > start) output_push_bytes(tty, bytes + start, i - start);
                output_push_bytes(tty, &cr, 1U);
                start = i;
            }
        }
        if (count > start) output_push_bytes(tty, bytes + start, count - start);
    }
    tty_state_changed(tty);
    return NEVA_STATUS_OK;
}

static void tty_echo(TtyState* tty, const uint8_t* bytes, uint32_t count) {
    if ((tty->flags & NEVA_TTY_FLAG_ECHO) != 0) {
        (void)ttyd_write_output(tty, bytes, count);
    }
}

static void tty_clear_edit(TtyState* tty, int echo) {
    static const uint8_t erase_sequence[] = { '\b', ' ', '\b' };
    while (tty->edit_length > 0) {
        tty->edit_length--;
        if (echo) tty_echo(tty, erase_sequence, sizeof(erase_sequence));
    }
}

static NevaStatus tty_commit_edit(TtyState* tty, int newline) {
    uint32_t required = tty->edit_length + (newline ? 1U : 0U);
    if (required > NEVA_TTY_INPUT_CAPACITY - tty->input.count) {
        return NEVA_STATUS_WOULD_BLOCK;
    }
    for (uint16_t i = 0; i < tty->edit_length; i++) {
        (void)input_push(tty, tty->edit[i]);
    }
    if (newline) (void)input_push(tty, '\n');
    if (required) {
        uint32_t last = (tty->input.head + tty->input.count - 1U) % NEVA_TTY_INPUT_CAPACITY;
        tty_owner(tty)->input_kind[last] = 1;
    }
    tty->edit_length = 0;
    tty_state_changed(tty);
    return NEVA_STATUS_OK;
}

void ttyd_signal_foreground(TtyState* tty, uint32_t signal_number) {
    if (!tty->foreground_group || !tty->foreground_generation) return;
    (void)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_SIGNAL,
                  signal_number, tty->foreground_generation);
}

NevaStatus ttyd_input_byte(TtyState* tty, uint8_t byte) {
    if (!tty || tty->hung_up) return NEVA_STATUS_PEER_CLOSED;
    TtyOwnership* owner = tty_owner(tty);
    if (owner->extended || owner->posix) {
        if (owner->input_flags & NEVA_TTY_INPUT_STRIP) byte &= 0x7fU;
        if (byte == '\r') {
            if (owner->input_flags & NEVA_TTY_INPUT_IGNORE_CR) return NEVA_STATUS_OK;
            if (owner->input_flags & NEVA_TTY_INPUT_CR_TO_NL) byte = '\n';
        } else if (byte == '\n' && (owner->input_flags & NEVA_TTY_INPUT_NL_TO_CR)) byte = '\r';
    } else if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) && byte == '\r') byte = '\n';
    if ((tty->flags & NEVA_TTY_FLAG_SIGNALS) != 0
        && ((tty->attributes.intr && byte == tty->attributes.intr)
            || (tty->attributes.susp && byte == tty->attributes.susp)
            || (tty_owner(tty)->quit && byte == tty_owner(tty)->quit))) {
        ttyd_signal_foreground(
            tty, byte == tty->attributes.intr ? SIGINT : byte == tty->attributes.susp ? SIGTSTP : SIGQUIT);
        if (!(tty->flags & NEVA_TTY_FLAG_NOFLSH)) {
            tty_clear_edit(tty, 0);
            tty->input.head = tty->input.count = 0;
            ttyd_output_clear(tty);
        }
        // GAP-05: Echo actual configured c_cc character dynamically.
        uint8_t echo_buf[3];
        uint32_t echo_len = 0;
        if (byte < 0x20U || byte == 0x7FU) {
            echo_buf[echo_len++] = '^';
            echo_buf[echo_len++] = (uint8_t)(byte ^ 0x40U);
        } else {
            echo_buf[echo_len++] = byte;
        }
        echo_buf[echo_len++] = '\n';
        tty_echo(tty, echo_buf, echo_len);
        tty_state_changed(tty);
        return NEVA_STATUS_OK;
    }
    if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) == 0) {
        if (input_push(tty, byte) < 0) return NEVA_STATUS_WOULD_BLOCK;
        tty_echo(tty, &byte, 1);
        tty_state_changed(tty);
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.erase && byte == tty->attributes.erase) {
        if (tty->edit_length > 0) {
            static const uint8_t erase_sequence[] = { '\b', ' ', '\b' };
            tty->edit_length--;
            if ((!owner->extended && !owner->posix) || (tty->flags & NEVA_TTY_FLAG_ECHO_ERASE)) {
                tty_echo(tty, erase_sequence, sizeof(erase_sequence));
            } else tty_echo(tty, &byte, 1);
        }
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.kill && byte == tty->attributes.kill) {
        if (owner->extended || owner->posix) {
            tty_clear_edit(tty, 0);
            uint8_t echo = (tty->flags & NEVA_TTY_FLAG_ECHO_KILL) ? '\n' : byte;
            tty_echo(tty, &echo, 1);
        } else tty_clear_edit(tty, 1);
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.eof && byte == tty->attributes.eof) {
        if (tty->edit_length == 0) {
            if (input_push(tty, 0) < 0) return NEVA_STATUS_WOULD_BLOCK;
            uint32_t last = (tty->input.head + tty->input.count - 1U) % NEVA_TTY_INPUT_CAPACITY;
            tty_owner(tty)->input_kind[last] = 2;
            tty_state_changed(tty);
            return NEVA_STATUS_OK;
        }
        return tty_commit_edit(tty, 0);
    }
    if (byte == '\n') {
        static const uint8_t newline = '\n';
        NevaStatus status = tty_commit_edit(tty, 1);
        if (status == NEVA_STATUS_OK) {
            if (tty->flags & NEVA_TTY_FLAG_ECHO_NEWLINE) (void)ttyd_write_output(tty, &newline, 1);
            else tty_echo(tty, &newline, 1);
        }
        return status;
    }
    uint32_t edit_capacity = owner->posix || owner->extended ? TTY_EDIT_CAPACITY : 128U;
    if (tty->edit_length >= edit_capacity) {
        return NEVA_STATUS_LIMIT_REACHED;
    }
    tty->edit[tty->edit_length++] = byte;
    tty_echo(tty, &byte, 1);
    return NEVA_STATUS_OK;
}

NevaStatus ttyd_input(TtyState* tty, const uint8_t* bytes,
                            uint32_t count) {
    if (!bytes || count == 0 || count > NEVA_TTY_IO_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) == 0
        && count > NEVA_TTY_INPUT_CAPACITY - tty->input.count) {
        return NEVA_STATUS_WOULD_BLOCK;
    }
    for (uint32_t i = 0; i < count; i++) {
        NevaStatus status = ttyd_input_byte(tty, bytes[i]);
        if (status != NEVA_STATUS_OK) return status;
    }
    return NEVA_STATUS_OK;
}

void ttyd_detach_session(TtyState* tty, int signal_leader) {
    TtyOwnership* owner = tty_owner(tty);
    if (owner->session_leader) {
        NevaProcessInfoV1 leader;
        int foreground_leader = tty->foreground_group
            && (NevaStatus)(int64_t)sys_rpc(owner->session_leader, PROCESS_RPC_QUERY,
                (uintptr_t)&leader, sizeof(leader)) == NEVA_STATUS_OK
            && (NevaStatus)(int64_t)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
                leader.process_id, tty->foreground_generation) == NEVA_STATUS_OK;
        if (signal_leader && !foreground_leader) {
            (void)sys_rpc(owner->session_leader, PROCESS_RPC_SIGNAL, SIGHUP, 0);
        }
        (void)sys_handle_close(owner->session_leader);
        owner->session_leader = 0;
    }
    int had_session = (tty->session_id != 0 || tty->foreground_group != 0);
    tty->session_id = 0;
    owner->job_control_id = 0;
    if (tty->foreground_group) {
        ttyd_signal_foreground(tty, SIGHUP);
        // A stopped foreground job must resume to observe terminal loss.
        if (signal_leader) ttyd_signal_foreground(tty, SIGCONT);
        (void)sys_handle_close(tty->foreground_group);
        tty->foreground_group = 0;
    }
    // SC-SEC-09: UART vhangup — rotate client epoch on session detach so
    // retained client handles from the ended session cannot sniff future input.
    if (tty->uart && had_session) {
        g_uart_epoch++;
        if (g_uart_epoch == 0ULL) g_uart_epoch = 1ULL;
        ttyd_audit_log(0, "uart_vhangup", 0, 0, g_uart_epoch, "ok");
    }
    tty_state_changed(tty);
}

void ttyd_hangup(TtyState* tty) {
    if (!tty || tty->hung_up) return;
    tty->hung_up = 1;
    ttyd_detach_session(tty, 1);
}

void ttyd_init(TtyState* tty, uint64_t terminal_id, int uart) {
    memset(tty, 0, sizeof(*tty));
    tty->active = 1;
    tty_owner(tty)->minimum = 1;
    tty_owner(tty)->quit = 0x1c;
    tty_owner(tty)->input_flags = NEVA_TTY_INPUT_CR_TO_NL;
    tty->uart = uart != 0;
    tty->flags = NEVA_TTY_FLAG_CANONICAL | NEVA_TTY_FLAG_ECHO
        | NEVA_TTY_FLAG_SIGNALS;
    tty->rows = 24;
    tty->columns = 80;
    tty->terminal_id = terminal_id;
    tty->last_heartbeat_ms = uptime_ms();
    tty->attributes = (NevaTtyAttributesV1){
        .magic = NEVA_TTY_ATTRIBUTES_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(tty->attributes),
        .flags = tty->flags,
        .erase = NEVA_TTY_DEFAULT_ERASE,
        .kill = NEVA_TTY_DEFAULT_KILL,
        .eof = NEVA_TTY_DEFAULT_EOF,
        .intr = NEVA_TTY_DEFAULT_INTR,
        .susp = NEVA_TTY_DEFAULT_SUSP,
    };
}

