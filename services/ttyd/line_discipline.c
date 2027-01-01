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

// SILT-C18: Pop up to max_count queued input bytes in one call while respecting
// canonical record boundaries (kind==1) and EOF markers (kind==2).
uint32_t ttyd_input_pop_bulk(TtyState* tty, uint8_t* dst, uint32_t max_count,
                             uint8_t* record_end_out, uint8_t* eof_out) {
    if (record_end_out) *record_end_out = 0;
    if (eof_out) *eof_out = 0;
    if (!tty || !dst || max_count == 0 || tty->input.count == 0) return 0;
    const TtyOwnership* owner = tty_owner(tty);
    if (owner->input_kind[tty->input.head] == 2U) {
        tty->input.head = (uint16_t)((tty->input.head + 1U)
                                     % NEVA_TTY_INPUT_CAPACITY);
        tty->input.count--;
        if (eof_out) *eof_out = 1;
        return 0;
    }
    uint32_t got = 0;
    while (got < max_count && tty->input.count > 0) {
        uint8_t kind = owner->input_kind[tty->input.head];
        if (kind == 2U) break;
        dst[got++] = tty->input.bytes[tty->input.head];
        tty->input.head = (uint16_t)((tty->input.head + 1U)
                                     % NEVA_TTY_INPUT_CAPACITY);
        tty->input.count--;
        if (kind == 1U) {
            if (record_end_out) *record_end_out = 1;
            break;
        }
    }
    return got;
}

static void output_push_bytes(TtyState* tty, const uint8_t* bytes,
                              uint32_t count) {
    if (count == 0) return;
    if (ttyd_uses_posix_out(tty)) {
        TtyOwnership* owner = tty_owner(tty);
        uint8_t* ring = tty_posix_output(tty);
        uint32_t tail = (owner->posix_output_head + owner->posix_output_count)
            % TTYD_POSIX_OUTPUT_CAPACITY;
        uint32_t first = TTYD_POSIX_OUTPUT_CAPACITY - tail;
        if (first > count) first = count;
        memcpy(ring + tail, bytes, first);
        if (count > first) {
            memcpy(ring, bytes + first, count - first);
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
        uint8_t* ring = tty_posix_output(tty);
        uint32_t avail = owner->posix_output_count;
        uint32_t n = avail < max_count ? avail : max_count;
        if (n == 0) return 0;
        uint32_t first = TTYD_POSIX_OUTPUT_CAPACITY - owner->posix_output_head;
        if (first > n) first = n;
        memcpy(dst, ring + owner->posix_output_head, first);
        if (n > first) {
            memcpy(dst + first, ring, n - first);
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
    uint32_t free_space = cap - cur;
    if (!onlcr) {
        if (count > cap) return NEVA_STATUS_INVALID_ARGUMENT;
        if (count > free_space) {
            if (tty->output_queue_rejects != UINT32_MAX) {
                tty->output_queue_rejects++;
            }
            return NEVA_STATUS_WOULD_BLOCK;
        }
        output_push_bytes(tty, bytes, count);
    } else {
        // PERF-SILT-13: Fast single-pass ONLCR expansion when worst-case 2x fits
        // in free ring capacity; only pre-count newlines when near full.
        if (count * 2U > free_space) {
            uint32_t expanded = count;
            for (uint32_t i = 0; i < count; i++) {
                if (bytes[i] == '\n') expanded++;
            }
            if (expanded > cap) return NEVA_STATUS_INVALID_ARGUMENT;
            if (expanded > free_space) {
                if (tty->output_queue_rejects != UINT32_MAX) {
                    tty->output_queue_rejects++;
                }
                return NEVA_STATUS_WOULD_BLOCK;
            }
        }
        int use_posix = ttyd_uses_posix_out(tty);
        uint8_t* ring = use_posix ? tty_posix_output(tty) : tty->output.bytes;
        uint32_t mask_cap = use_posix
            ? TTYD_POSIX_OUTPUT_CAPACITY : NEVA_TTY_OUTPUT_CAPACITY;
        uint32_t head = use_posix ? tty_owner(tty)->posix_output_head
                                  : tty->output.head;
        uint32_t tail = (head + cur) % mask_cap;
        uint32_t written = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (bytes[i] == '\n') {
                ring[tail] = '\r';
                tail = (tail + 1U) % mask_cap;
                written++;
            }
            ring[tail] = bytes[i];
            tail = (tail + 1U) % mask_cap;
            written++;
        }
        if (use_posix) {
            tty_owner(tty)->posix_output_count += written;
        } else {
            tty->output.count = (uint16_t)(tty->output.count + written);
        }
    }
    tty_state_changed(tty);
    return NEVA_STATUS_OK;
}

// Batched input echo & state notification accumulator (SILT-C18 / PERF-SILT-13).
typedef struct {
    uint8_t echo[NEVA_TTY_INPUT_CAPACITY * 3U];
    uint32_t echo_len;
    int state_dirty;
} TtyInputBatch;

static void batch_echo_flush(TtyState* tty, TtyInputBatch* batch) {
    if (!batch || batch->echo_len == 0) return;
    uint32_t max_chunk = ttyd_uses_posix_out(tty)
        ? TTYD_POSIX_WRITE_MAX : NEVA_TTY_IO_MAX;
    uint32_t off = 0;
    while (off < batch->echo_len) {
        uint32_t chunk = batch->echo_len - off;
        if (chunk > max_chunk) chunk = max_chunk;
        (void)ttyd_write_output(tty, batch->echo + off, chunk);
        off += chunk;
    }
    batch->echo_len = 0;
}

static void batch_echo_raw(TtyState* tty, TtyInputBatch* batch,
                           const uint8_t* bytes, uint32_t count) {
    if (count == 0) return;
    if (!batch) {
        (void)ttyd_write_output(tty, bytes, count);
        return;
    }
    if (batch->echo_len + count > sizeof(batch->echo)) {
        batch_echo_flush(tty, batch);
    }
    if (count > sizeof(batch->echo)) {
        uint32_t max_chunk = ttyd_uses_posix_out(tty)
            ? TTYD_POSIX_WRITE_MAX : NEVA_TTY_IO_MAX;
        uint32_t off = 0;
        while (off < count) {
            uint32_t chunk = count - off;
            if (chunk > max_chunk) chunk = max_chunk;
            (void)ttyd_write_output(tty, bytes + off, chunk);
            off += chunk;
        }
        return;
    }
    memcpy(batch->echo + batch->echo_len, bytes, count);
    batch->echo_len += count;
}

static void tty_echo_batched(TtyState* tty, TtyInputBatch* batch,
                             const uint8_t* bytes, uint32_t count) {
    if ((tty->flags & NEVA_TTY_FLAG_ECHO) != 0) {
        batch_echo_raw(tty, batch, bytes, count);
    }
}

static uint16_t utf8_prev_char_pos(const uint8_t* buf, uint16_t len) {
    if (len == 0U) return 0U;
    uint16_t pos = (uint16_t)(len - 1U);
    if ((buf[pos] & 0xC0U) != 0x80U) {
        return pos;
    }
    uint16_t scan = pos;
    uint32_t cont = 0U;
    while (scan > 0U && (buf[scan] & 0xC0U) == 0x80U && cont < 3U) {
        scan--;
        cont++;
    }
    if ((buf[scan] & 0xC0U) == 0xC0U) {
        return scan;
    }
    return pos;
}

static void tty_clear_edit(TtyState* tty, int echo, TtyInputBatch* batch) {
    static const uint8_t erase_sequence[] = { '\b', ' ', '\b' };
    uint16_t cols = 0U;
    uint16_t len = tty->edit_length;
    while (len > 0U) {
        len = utf8_prev_char_pos(tty->edit, len);
        cols++;
    }
    tty->edit_length = 0;
    if (!echo || cols == 0U || (tty->flags & NEVA_TTY_FLAG_ECHO) == 0) return;
    if (batch) {
        for (uint16_t i = 0; i < cols; i++) {
            batch_echo_raw(tty, batch, erase_sequence, sizeof(erase_sequence));
        }
    } else {
        TtyInputBatch local = { .echo_len = 0, .state_dirty = 0 };
        for (uint16_t i = 0; i < cols; i++) {
            batch_echo_raw(tty, &local, erase_sequence, sizeof(erase_sequence));
        }
        batch_echo_flush(tty, &local);
    }
}

static NevaStatus tty_commit_edit(TtyState* tty, int newline,
                                  TtyInputBatch* batch) {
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
    if (batch) batch->state_dirty = 1;
    else tty_state_changed(tty);
    return NEVA_STATUS_OK;
}

void ttyd_signal_foreground(TtyState* tty, uint32_t signal_number) {
    if (!tty->foreground_group || !tty->foreground_generation) return;
    (void)sys_rpc(tty->foreground_group, PROCESS_GROUP_RPC_SIGNAL,
                  signal_number, tty->foreground_generation);
}

static NevaStatus input_byte_batched(TtyState* tty, uint8_t byte,
                                     TtyInputBatch* batch) {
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
            tty_clear_edit(tty, 0, batch);
            tty->input.head = tty->input.count = 0;
            ttyd_output_clear(tty);
            if (batch) batch->echo_len = 0;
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
        tty_echo_batched(tty, batch, echo_buf, echo_len);
        if (batch) batch->state_dirty = 1;
        else tty_state_changed(tty);
        return NEVA_STATUS_OK;
    }
    if ((tty->flags & NEVA_TTY_FLAG_CANONICAL) == 0) {
        if (input_push(tty, byte) < 0) return NEVA_STATUS_WOULD_BLOCK;
        tty_echo_batched(tty, batch, &byte, 1);
        if (batch) batch->state_dirty = 1;
        else tty_state_changed(tty);
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.erase && byte == tty->attributes.erase) {
        if (tty->edit_length > 0) {
            static const uint8_t erase_sequence[] = { '\b', ' ', '\b' };
            tty->edit_length = utf8_prev_char_pos(tty->edit, tty->edit_length);
            if ((!owner->extended && !owner->posix) || (tty->flags & NEVA_TTY_FLAG_ECHO_ERASE)) {
                tty_echo_batched(tty, batch, erase_sequence, sizeof(erase_sequence));
            } else tty_echo_batched(tty, batch, &byte, 1);
        }
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.kill && byte == tty->attributes.kill) {
        if (owner->extended || owner->posix) {
            tty_clear_edit(tty, 0, batch);
            uint8_t echo = (tty->flags & NEVA_TTY_FLAG_ECHO_KILL) ? '\n' : byte;
            tty_echo_batched(tty, batch, &echo, 1);
        } else tty_clear_edit(tty, 1, batch);
        return NEVA_STATUS_OK;
    }
    if (tty->attributes.eof && byte == tty->attributes.eof) {
        if (tty->edit_length == 0) {
            if (input_push(tty, 0) < 0) return NEVA_STATUS_WOULD_BLOCK;
            uint32_t last = (tty->input.head + tty->input.count - 1U) % NEVA_TTY_INPUT_CAPACITY;
            tty_owner(tty)->input_kind[last] = 2;
            if (batch) batch->state_dirty = 1;
            else tty_state_changed(tty);
            return NEVA_STATUS_OK;
        }
        return tty_commit_edit(tty, 0, batch);
    }
    if (byte == '\n') {
        static const uint8_t newline = '\n';
        NevaStatus status = tty_commit_edit(tty, 1, batch);
        if (status == NEVA_STATUS_OK) {
            if (tty->flags & NEVA_TTY_FLAG_ECHO_NEWLINE) {
                batch_echo_raw(tty, batch, &newline, 1);
            } else {
                tty_echo_batched(tty, batch, &newline, 1);
            }
        }
        return status;
    }
    uint32_t edit_capacity = owner->posix || owner->extended ? TTY_EDIT_CAPACITY : 128U;
    if (tty->edit_length >= edit_capacity) {
        return NEVA_STATUS_LIMIT_REACHED;
    }
    tty->edit[tty->edit_length++] = byte;
    tty_echo_batched(tty, batch, &byte, 1);
    return NEVA_STATUS_OK;
}

NevaStatus ttyd_input_byte(TtyState* tty, uint8_t byte) {
    return input_byte_batched(tty, byte, NULL);
}

void ttyd_drain_input_batch(TtyState* tty, const uint8_t* bytes, uint32_t count) {
    if (!tty || !bytes || count == 0) return;
    TtyInputBatch batch = { .echo_len = 0, .state_dirty = 0 };
    for (uint32_t i = 0; i < count; i++) {
        (void)input_byte_batched(tty, bytes[i], &batch);
    }
    batch_echo_flush(tty, &batch);
    if (batch.state_dirty) tty_state_changed(tty);
}

int64_t ttyd_input_posix_master(TtyState* tty, const uint8_t* bytes,
                                uint32_t count) {
    TtyInputBatch batch = { .echo_len = 0, .state_dirty = 0 };
    uint32_t accepted = 0;
    NevaStatus status = NEVA_STATUS_OK;
    uint32_t cap = ttyd_output_capacity(tty);
    while (accepted < count) {
        if (tty->flags & (NEVA_TTY_FLAG_ECHO | NEVA_TTY_FLAG_ECHO_NEWLINE)) {
            uint32_t out_avail = cap - ttyd_output_count(tty);
            // Reserve worst-case ONLCR echo space for pending batch + next byte.
            if (batch.echo_len * 2U + 4U > out_avail) {
                batch_echo_flush(tty, &batch);
                out_avail = cap - ttyd_output_count(tty);
                if (4U > out_avail) {
                    status = NEVA_STATUS_WOULD_BLOCK;
                    break;
                }
            }
        }
        status = input_byte_batched(tty, bytes[accepted], &batch);
        if (status != NEVA_STATUS_OK) break;
        accepted++;
    }
    batch_echo_flush(tty, &batch);
    if (batch.state_dirty) tty_state_changed(tty);
    return accepted ? (int64_t)accepted : (int64_t)status;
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
    TtyInputBatch batch = { .echo_len = 0, .state_dirty = 0 };
    NevaStatus status = NEVA_STATUS_OK;
    for (uint32_t i = 0; i < count; i++) {
        status = input_byte_batched(tty, bytes[i], &batch);
        if (status != NEVA_STATUS_OK) break;
    }
    batch_echo_flush(tty, &batch);
    if (batch.state_dirty) tty_state_changed(tty);
    return status;
}

void ttyd_attach_session_leader(TtyOwnership* owner, uint32_t leader) {
    if (!owner) return;
    if (owner->leader_exit_event) {
        (void)sys_handle_close(owner->leader_exit_event);
        owner->leader_exit_event = 0;
    }
    owner->session_leader = leader;
    if (leader) {
        int64_t ev = (int64_t)sys_rpc(leader, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
        if (ev > 0 && ev <= UINT32_MAX) {
            owner->leader_exit_event = (uint32_t)ev;
        }
    }
}

void ttyd_detach_session(TtyState* tty, int signal_leader) {
    TtyOwnership* owner = tty_owner(tty);
    if (owner->leader_exit_event) {
        (void)sys_handle_close(owner->leader_exit_event);
        owner->leader_exit_event = 0;
    }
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

