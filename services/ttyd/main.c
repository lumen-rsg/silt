#include "ttyd_internal.h"

uint32_t g_port;
uint32_t g_binding;
uint32_t g_console;
uint32_t g_system;
uint32_t g_state_event;
TtyState g_uart;
TtyState g_pairs[NEVA_TTY_MAX_PAIRS];

TtyOwnership g_uart_owner;
TtyOwnership g_pair_owners[NEVA_TTY_MAX_PAIRS];
uint64_t g_next_terminal_id;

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
    return sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0,
        NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK;
}

static void drain_uart(void) {
    for (;;) {
        uint8_t byte = (uint8_t)sys_rpc(g_console, CONSOLE_RPC_GETC, 0, 0);
        if (byte == 0) break;
        // Bytes received in the recovery gap have no authenticated owner.
        if (!g_uart.foreground_group) continue;
        (void)ttyd_input_byte(&g_uart, byte);
    }
}

static void expire_master_leases(void) {
    uint64_t now = uptime_ms();
    for (uint32_t i = 0; i < NEVA_TTY_MAX_PAIRS; i++) {
        TtyState* tty = &g_pairs[i];
        if (!tty->active) continue;
        TtyOwnership* owner = &g_pair_owners[i];
        if (owner->posix) {
            int64_t masters = (int64_t)sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE,
                tty->terminal_id - 1U, NEVA_OBJECT_TYPE_PTY_MASTER);
            int64_t slaves = (int64_t)sys_rpc(g_port, SERVICE_PORT_RPC_COUNT_REMOTE,
                tty->terminal_id, NEVA_OBJECT_TYPE_PTY_SLAVE);
            if (masters == 0) ttyd_hangup(tty);
            if (masters == 0 && slaves == 0) {
                if (owner->state_event) (void)sys_handle_close(owner->state_event);
                memset(tty, 0, sizeof(*tty)); memset(owner, 0, sizeof(*owner));
            }
        } else if (!tty->hung_up && now - tty->last_heartbeat_ms > NEVA_TTY_MASTER_LEASE_MS) {
            ttyd_hangup(tty);
        }
        if (owner->session_leader) {
            NevaProcessInfoV1 leader;
            if ((NevaStatus)(int64_t)sys_rpc(owner->session_leader, PROCESS_RPC_QUERY,
                    (uintptr_t)&leader, sizeof(leader)) != NEVA_STATUS_OK
                || leader.state == NEVA_PROCESS_EXITED) ttyd_detach_session(tty, 0);
        }
    }
}

void main(void) {
    g_port = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    g_console = startup_handle("console", 0);
    g_system = startup_handle("system", 0);
    int64_t read_event = sys_event_create(0, UINT64_MAX);
    int64_t state_event = sys_event_create(0, UINT64_MAX);
    if (!g_port || !g_console || !g_system || read_event <= 0
        || read_event > UINT32_MAX || state_event <= 0
        || state_event > UINT32_MAX) {
        neva_println("C8_TTYD: FAIL bootstrap");
        sys_exit(1);
    }
    g_state_event = (uint32_t)state_event;
    const NevaStartupInfoV1* startup = (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    g_next_terminal_id = ((uint64_t)startup->instance_generation << 32) | 3U;
    ttyd_init(&g_uart, TTY_UART_OBJECT_ID, 1);
    if ((int64_t)sys_rpc(
            g_console, CONSOLE_RPC_REGISTER_READ_EVENT,
            (uint32_t)read_event, 0) != 0) {
        neva_println("C8_TTYD: FAIL UART event");
        sys_exit(1);
    }
    g_binding = bind_port((uint32_t)read_event);
    if (!g_binding
        || (NevaStatus)(int64_t)sys_rpc(
               g_binding, SERVICE_BINDING_RPC_REGISTER_PEER_EVENT,
               g_state_event, 0) != NEVA_STATUS_OK
        || !notify_ready()) {
        neva_println("C8_TTYD: FAIL bind");
        sys_exit(1);
    }
    neva_println("C8_TTYD: EL0 line discipline ready");

    uint64_t now_ms = uptime_ms();
    uint64_t last_uart_ms = now_ms;
    uint64_t last_lease_ms = now_ms;
    uint32_t burst = 0;

    for (;;) {
        uint64_t deadline = (now_ms + 250U) * 1000000ULL;
        NevaServiceInvocation call = sys_service_recv_or_wake(
            g_binding, deadline);
        if (call.status != NEVA_STATUS_OK) {
            burst = 0;
            now_ms = uptime_ms();
            last_uart_ms = now_ms;
            drain_uart();
            if (now_ms - last_lease_ms >= 250U) {
                expire_master_leases();
                last_lease_ms = now_ms;
            }
            continue;
        }
        if ((++burst & 63U) == 0) {
            now_ms = uptime_ms();
            if (now_ms - last_uart_ms >= 20U) {
                drain_uart();
                last_uart_ms = now_ms;
            }
            if (now_ms - last_lease_ms >= 250U) {
                expire_master_leases();
                last_lease_ms = now_ms;
            }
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
