#include "ttyd_internal.h"

uint32_t g_port;
uint32_t g_binding;
uint32_t g_console;
uint32_t g_system;
uint32_t g_state_event;
uint32_t g_peer_reader;
uint32_t g_peer_writer;
uint32_t g_active_pair_count;
TtyState g_uart;
TtyState g_pairs[NEVA_TTY_MAX_PAIRS];

TtyOwnership g_uart_owner;
TtyOwnership g_pair_owners[NEVA_TTY_MAX_PAIRS];
uint8_t g_posix_outputs[NEVA_TTY_MAX_PAIRS][TTYD_POSIX_OUTPUT_CAPACITY];
uint64_t g_next_terminal_id;
uint64_t g_next_terminal_seq;
uint64_t g_uart_epoch;
uint32_t g_startup_generation;
static uint32_t g_control_handle;
static uint32_t g_unit_id;
static uint64_t g_last_watchdog_ms;
static int64_t g_watchdog_slot = -1;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    return neva_startup_find(name, &record) == NEVA_STATUS_OK
            && (type == 0 || record.object_type == type)
        ? record.handle : NEVA_INVALID_HANDLE;
}


static uint32_t bind_port(uint32_t receive_event) {
    NevaStartupHandleV1 domain_record;
    NevaServicePortInfoV1 info;
    if (neva_startup_find("domain", &domain_record) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               g_port, SERVICE_PORT_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return 0;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain_record.handle,
        .receive_event_handle = receive_event,
    };
    int64_t result = (int64_t)sys_rpc(
        g_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    if (sys_service_call(
            control, INITD_CONTROL_READY, startup->unit_id,
            startup->instance_generation, 0, 0,
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        return 0;
    }
    g_control_handle = control;
    g_unit_id = startup->unit_id;
    g_last_watchdog_ms = uptime_ms();
    return 1;
}

static void maybe_send_watchdog(uint64_t now_ms) {
    if (!g_control_handle
        || now_ms - g_last_watchdog_ms < TTYD_WATCHDOG_INTERVAL_MS) {
        return;
    }
    if (g_watchdog_slot >= 0) {
        NevaServiceResult prev = sys_service_wait((uint64_t)g_watchdog_slot, 0);
        if (prev.status == NEVA_STATUS_WOULD_BLOCK) return;
        g_watchdog_slot = -1;
    }
    g_last_watchdog_ms = now_ms;
    uint64_t deadline = (now_ms + 2000ULL) * 1000000ULL;
    int64_t slot = sys_service_async_call(
        g_control_handle, INITD_CONTROL_WATCHDOG, g_unit_id,
        g_startup_generation, 0, 0, deadline);
    if (slot >= 0) {
        g_watchdog_slot = slot;
    } else if (slot == NEVA_STATUS_ACCESS_DENIED) {
        (void)sys_service_call(
            g_control_handle, INITD_CONTROL_WATCHDOG, g_unit_id,
            g_startup_generation, 0, 0, deadline);
    }
}

static void drain_uart(void) {
    uint8_t rx[NEVA_TTY_INPUT_CAPACITY];
    uint32_t count = 0;
    // SC-SEC-09: Check signed return value so error (-1) never casts to 0xFF
    // and loops infinitely; bound per-drain batch to prevent starvation.
    for (uint32_t n = 0; n < NEVA_TTY_INPUT_CAPACITY; n++) {
        int64_t raw = (int64_t)sys_rpc(g_console, CONSOLE_RPC_GETC, 0, 0);
        if (raw <= 0 || raw > 255) break;
        // Bytes received in the recovery gap have no authenticated owner.
        if (!g_uart.foreground_group) continue;
        rx[count++] = (uint8_t)raw;
    }
    if (count > 0) {
        // SILT-C18: Batch line-discipline echo and state signaling once per RX burst.
        ttyd_drain_input_batch(&g_uart, rx, count);
    }
}

static int leader_is_exited(TtyOwnership* owner) {
    if (!owner->session_leader) return 0;
    if (owner->leader_exit_event
        && sys_event_wait(owner->leader_exit_event, 0,
                          EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK)
               == NEVA_STATUS_WOULD_BLOCK) {
        return 0;
    }
    NevaProcessInfoV1 leader;
    return (NevaStatus)(int64_t)sys_rpc(
               owner->session_leader, PROCESS_RPC_QUERY,
               (uintptr_t)&leader, sizeof(leader)) != NEVA_STATUS_OK
        || leader.state == NEVA_PROCESS_EXITED;
}

void ttyd_check_uart_leader(void) {
    if (leader_is_exited(&g_uart_owner)) {
        ttyd_detach_session(&g_uart, 0);
    }
}

void ttyd_expire_master_leases(uint64_t now) {
    if (g_active_pair_count > 0) {
        for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
            TtyState* tty = &g_pairs[i];
            if (!tty->active) continue;
            TtyOwnership* owner = &g_pair_owners[i];
            int64_t masters = (int64_t)sys_rpc(
                g_port, SERVICE_PORT_RPC_COUNT_REMOTE,
                tty->terminal_id - 1U, NEVA_OBJECT_TYPE_PTY_MASTER);
            int64_t slaves = (int64_t)sys_rpc(
                g_port, SERVICE_PORT_RPC_COUNT_REMOTE,
                tty->terminal_id, NEVA_OBJECT_TYPE_PTY_SLAVE);
            if (owner->posix) {
                if (masters == 0) ttyd_hangup(tty);
            } else {
                if (!tty->hung_up
                    && (masters == 0
                        || now - tty->last_heartbeat_ms > NEVA_TTY_MASTER_LEASE_MS)) {
                    ttyd_hangup(tty);
                }
            }
            // SC-SEC-09: Reclaim BOTH POSIX and non-POSIX slots and close
            // state_event once all master and slave remotes are closed.
            if (masters == 0 && slaves == 0) {
                if (owner->session_leader) (void)sys_handle_close(owner->session_leader);
                if (owner->leader_exit_event) (void)sys_handle_close(owner->leader_exit_event);
                if (tty->foreground_group) (void)sys_handle_close(tty->foreground_group);
                if (owner->state_event) (void)sys_handle_close(owner->state_event);
                memset(tty, 0, sizeof(*tty));
                memset(owner, 0, sizeof(*owner));
                if (g_active_pair_count > 0) g_active_pair_count--;
                continue;
            }
            if (leader_is_exited(owner)) {
                ttyd_detach_session(tty, 0);
            }
        }
    }
    ttyd_check_uart_leader();
}

void main(void) {
    g_port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    g_console = startup_handle("console", 0);
    g_system = startup_handle("system", 0);
    // Binary receive/UART event prevents unbounded token accumulation.
    int64_t read_event = sys_event_create(0, 1);
    int64_t state_event = sys_event_create(0, UINT64_MAX);
    if (!g_port || !g_console || !g_system || read_event <= 0
        || read_event > UINT32_MAX || state_event <= 0
        || state_event > UINT32_MAX) {
        neva_log_err("TTYD: FAIL bootstrap");
        sys_exit(1);
    }
    // SILT-H41: Dedicated lifecycle-only ByteStream peer channel for sessiond.
    // Never written to; closing g_peer_writer on ttyd crash immediately wakes
    // sessiond without waking it on keystrokes or stealing g_state_event tokens.
    if (sys_byte_stream_create(&g_peer_reader, &g_peer_writer) != NEVA_STATUS_OK
        || !g_peer_reader || !g_peer_writer) {
        neva_log_err("TTYD: FAIL peer stream");
        sys_exit(1);
    }
    g_state_event = (uint32_t)state_event;
    const NevaStartupInfoV1* startup = (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    g_startup_generation = startup->instance_generation;
    g_next_terminal_seq = 1ULL;
    g_uart_epoch = 1ULL;
    g_next_terminal_id = ttyd_make_terminal_id(0U, g_next_terminal_seq);
    ttyd_init(&g_uart, TTY_UART_OBJECT_ID, 1);
    if ((int64_t)sys_rpc(
            g_console, CONSOLE_RPC_REGISTER_READ_EVENT,
            (uint32_t)read_event, 0) != 0) {
        neva_log_err("TTYD: FAIL UART event");
        sys_exit(1);
    }
    g_binding = bind_port((uint32_t)read_event);
    if (!g_binding
        || (NevaStatus)(int64_t)sys_rpc(
               g_binding, SERVICE_BINDING_RPC_REGISTER_PEER_EVENT,
               g_state_event, 0) != NEVA_STATUS_OK
        || !notify_ready()) {
        neva_log_err("TTYD: FAIL bind");
        sys_exit(1);
    }
    neva_log_ok("TTYD: EL0 line discipline ready");

    uint64_t now_ms = uptime_ms();
    uint64_t last_uart_ms = now_ms;
    uint64_t last_lease_ms = now_ms;
    uint32_t burst = 0;

    for (;;) {
        // SILT-H37: When no PTY pairs are active, sleep until the 5 s watchdog
        // deadline (0.2 Hz) instead of polling leases at 4 Hz (250 ms).
        uint64_t next_wake_ms = g_control_handle
            ? (g_last_watchdog_ms + TTYD_WATCHDOG_INTERVAL_MS)
            : (now_ms + TTYD_WATCHDOG_INTERVAL_MS);
        if (g_active_pair_count > 0) {
            uint64_t lease_due = last_lease_ms + 250U;
            if (lease_due < next_wake_ms) next_wake_ms = lease_due;
        }
        if (next_wake_ms <= now_ms) next_wake_ms = now_ms + 1U;
        NevaServiceInvocation call = sys_service_recv_or_wake(
            g_binding, next_wake_ms * 1000000ULL);
        if (call.status != NEVA_STATUS_OK) {
            burst = 0;
            now_ms = uptime_ms();
            last_uart_ms = now_ms;
            drain_uart();
            if ((g_active_pair_count > 0 && now_ms - last_lease_ms >= 250U)
                || call.status == NEVA_STATUS_TIMED_OUT) {
                ttyd_expire_master_leases(now_ms);
                last_lease_ms = now_ms;
            }
            maybe_send_watchdog(now_ms);
            continue;
        }
        if ((++burst & 15U) == 0) {
            now_ms = uptime_ms();
            if (now_ms - last_uart_ms >= 10U) {
                drain_uart();
                last_uart_ms = now_ms;
            }
            if (g_active_pair_count > 0 && now_ms - last_lease_ms >= 250U) {
                ttyd_expire_master_leases(now_ms);
                last_lease_ms = now_ms;
            }
            maybe_send_watchdog(now_ms);
        }
        if (call.object_type == NEVA_OBJECT_TYPE_TTY_CONTROLLER
            && call.interface_id == NEVA_TTY_CONTROLLER_INTERFACE_ID
            && (call.object_id == TTY_UART_OBJECT_ID || call.object_id == TTY_CLIENT_CONTROLLER_ID)) {
            ttyd_serve_controller(&call);
        } else if (call.object_type == NEVA_OBJECT_TYPE_PTY_MASTER
                   && call.interface_id == NEVA_PTY_MASTER_INTERFACE_ID) {
            ttyd_serve_master(&call);
        } else if (call.object_type == NEVA_OBJECT_TYPE_PTY_SLAVE
                   && call.interface_id == NEVA_PTY_SLAVE_INTERFACE_ID) {
            ttyd_serve_slave(&call);
        } else {
            (void)sys_service_reply(
                g_binding, call.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
        }
        // Admission transfers are transient for every method, including
        // rejected requests. Durable ownership always uses a separate handle.
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
    }
}
