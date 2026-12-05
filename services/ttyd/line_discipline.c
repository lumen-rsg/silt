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

static int output_push(TtyState* tty, const uint8_t* bytes, uint32_t count) {
    if (count > NEVA_TTY_OUTPUT_CAPACITY - tty->output.count) {
        if (tty->output_queue_rejects != UINT32_MAX) {
            tty->output_queue_rejects++;
        }
        return -1;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint16_t tail = (uint16_t)((tty->output.head + tty->output.count)
                                   % NEVA_TTY_OUTPUT_CAPACITY);
        tty->output.bytes[tail] = bytes[i];
        tty->output.count++;
    }
    return 0;
}

int ttyd_output_pop(TtyState* tty, uint8_t* byte) {
    if (tty->output.count == 0) return -1;
    *byte = tty->output.bytes[tty->output.head];
    tty->output.head = (uint16_t)((tty->output.head + 1U)
                                  % NEVA_TTY_OUTPUT_CAPACITY);
    tty->output.count--;
    return 0;
}

NevaStatus ttyd_write_output(TtyState* tty, const uint8_t* bytes,
                                   uint32_t count) {
    if (!tty || !bytes || count == 0 || count > NEVA_TTY_IO_MAX) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (tty->hung_up) return NEVA_STATUS_PEER_CLOSED;
    if (tty->uart) {
        // PRINT's bound includes its terminating NUL. A full 512-byte tty
        // payload therefore needs two console calls; never acknowledge a
        // rejected chunk. Embedded NULs use the byte interface explicitly.
        char text[CONSOLE_RPC_TEXT_MAX];
        uint32_t sent = 0;
        while (sent < count) {
            if (bytes[sent] == 0) {
                if ((int64_t)sys_rpc(g_console, CONSOLE_RPC_PUTC, 0, 0) < 0) return NEVA_STATUS_IO;
                sent++;
                continue;
            }
            uint32_t length = 0;
            while (sent + length < count && length < sizeof(text) - 1U && bytes[sent + length]) {
                text[length] = (char)bytes[sent + length];
                length++;
            }
            text[length] = '\0';
            if ((int64_t)sys_rpc(g_console, CONSOLE_RPC_PRINT, (uintptr_t)text, 0) < 0)
                return NEVA_STATUS_IO;
            sent += length;
        }
        return NEVA_STATUS_OK;
    }
    int onlcr = (tty->flags & (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR))
        == (NEVA_TTY_FLAG_OPOST | NEVA_TTY_FLAG_ONLCR);
    uint32_t expanded = count;
    if (onlcr) {
        for (uint32_t i = 0; i < count; i++) {
            if (bytes[i] == '\n') expanded++;
        }
    }
    if (expanded > NEVA_TTY_OUTPUT_CAPACITY) return NEVA_STATUS_INVALID_ARGUMENT;
    if (expanded > NEVA_TTY_OUTPUT_CAPACITY - tty->output.count) {
        if (tty->output_queue_rejects != UINT32_MAX) {
            tty->output_queue_rejects++;
        }
        return NEVA_STATUS_WOULD_BLOCK;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (onlcr && bytes[i] == '\n') {
            static const uint8_t cr = '\r';
            (void)output_push(tty, &cr, 1);
        }
        (void)output_push(tty, &bytes[i], 1);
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
        static const uint8_t interrupt_echo[] = { '^', 'C', '\n' };
        static const uint8_t suspend_echo[] = { '^', 'Z', '\n' };
        static const uint8_t quit_echo[] = { '^', '\\', '\n' };
        ttyd_signal_foreground(
            tty, byte == tty->attributes.intr ? SIGINT : byte == tty->attributes.susp ? SIGTSTP : SIGQUIT);
        if (!(tty->flags & NEVA_TTY_FLAG_NOFLSH)) {
            tty_clear_edit(tty, 0);
            tty->input.head = tty->input.count = 0;
            tty->output.head = tty->output.count = 0;
        }
        tty_echo(tty,
                 byte == tty->attributes.intr
                    ? interrupt_echo : byte == tty->attributes.susp ? suspend_echo : quit_echo,
                 3);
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
    tty->session_id = 0;
    owner->job_control_id = 0;
    if (tty->foreground_group) {
        ttyd_signal_foreground(tty, SIGHUP);
        // A stopped foreground job must resume to observe terminal loss.
        if (signal_leader) ttyd_signal_foreground(tty, SIGCONT);
        (void)sys_handle_close(tty->foreground_group);
        tty->foreground_group = 0;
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

