#pragma once

#include "libneva.h"
#include "signal.h"
#include "console_limits.h"

#define TTY_UART_OBJECT_ID 1ULL
#define TTY_CLIENT_CONTROLLER_ID 2ULL
#define TTY_UART_CLIENT_EPOCH_BASE (1ULL << 48)
#define TTYD_MAX_PAIRS_PER_UID 4U
#define TTY_EDIT_CAPACITY 255U
#define INITD_CONTROL_READY 1U
#define INITD_CONTROL_WATCHDOG 2U
#define TTYD_WATCHDOG_INTERVAL_MS 5000ULL
#define TTYD_POSIX_OUTPUT_CAPACITY 16384U
#define TTYD_POSIX_WRITE_MAX 4096U
#define NEVA_TTY_EVENT_LIFECYCLE 1U

typedef struct {
    uint8_t bytes[NEVA_TTY_INPUT_CAPACITY];
    uint16_t head;
    uint16_t count;
} InputQueue;

typedef struct {
    uint8_t bytes[NEVA_TTY_OUTPUT_CAPACITY];
    uint16_t head;
    uint16_t count;
} OutputQueue;

typedef struct {
    uint8_t active;
    uint8_t uart;
    uint8_t hung_up;
    uint8_t eof_pending;
    uint32_t flags;
    uint32_t rows;
    uint32_t columns;
    uint32_t foreground_group;
    uint32_t foreground_generation;
    uint64_t session_id;
    uint64_t terminal_id;
    uint64_t last_heartbeat_ms;
    NevaTtyAttributesV1 attributes;
    InputQueue input;
    OutputQueue output;
    uint8_t edit[TTY_EDIT_CAPACITY];
    uint16_t edit_length;
    uint32_t input_queue_rejects;
    uint32_t output_queue_rejects;
} TtyState;

// Read-only QEMU snapshots inspect these scalars without shipping EL0 DWARF.
// Keep the diagnostic layout in tools/qemu_snapshot.py synchronized.
_Static_assert(sizeof(TtyState) == 1136 && offsetof(TtyState, flags) == 4
    && offsetof(TtyState, foreground_group) == 16 && offsetof(TtyState, foreground_generation) == 20
    && offsetof(TtyState, session_id) == 24 && offsetof(TtyState, edit_length) == 1120
    && offsetof(TtyState, input.head) == 344 && offsetof(TtyState, input.count) == 346
    && offsetof(TtyState, output.count) == 862, "update QEMU terminal snapshot layout");

typedef struct {
    uint64_t job_control_id;
    uint32_t session_leader;
    uint32_t leader_exit_event;
    uint32_t owner_uid;
    uint32_t state_event;
    uint8_t posix;
    uint8_t granted;
    uint8_t unlocked;
    uint8_t slave_opened;
    uint8_t minimum;
    uint8_t timeout_deciseconds;
    uint8_t quit;
    uint8_t input_flags;
    uint8_t extended;
    uint8_t input_kind[NEVA_TTY_INPUT_CAPACITY];
    uint32_t posix_output_head;
    uint32_t posix_output_count;
} TtyOwnership;

extern uint32_t g_port;
extern uint32_t g_binding;
extern uint32_t g_console;
extern uint32_t g_system;
extern uint32_t g_state_event;
extern uint32_t g_peer_reader;
extern uint32_t g_peer_writer;
extern uint32_t g_active_pair_count;
extern TtyState g_uart;
extern TtyState g_pairs[NEVA_TTY_MAX_PAIRS];
extern TtyOwnership g_uart_owner;
extern TtyOwnership g_pair_owners[NEVA_TTY_MAX_PAIRS];
extern uint8_t g_posix_outputs[NEVA_TTY_MAX_PAIRS][TTYD_POSIX_OUTPUT_CAPACITY];
extern uint64_t g_next_terminal_id;
extern uint64_t g_next_terminal_seq;
extern uint64_t g_uart_epoch;
extern uint32_t g_startup_generation;

static inline uint32_t ttyd_caller_tgid(const NevaServiceInvocation* call) {
    return (call && call->caller_tgid != 0U)
        ? call->caller_tgid : (call ? call->caller_pid : 0U);
}

static inline uint64_t ttyd_make_terminal_id(uint32_t slot, uint64_t seq) {
    return (((uint64_t)(g_startup_generation & 0xFFFFFFU)) << 40)
        | (((seq & 0xFFFFFFULL) ? (seq & 0xFFFFFFULL) : 1ULL) << 16)
        | ((((uint64_t)slot) & 0x7FFFULL) << 1)
        | 1ULL;
}

static inline TtyOwnership* tty_owner(TtyState* tty) {
    return tty == &g_uart ? &g_uart_owner : &g_pair_owners[tty - g_pairs];
}

static inline uint8_t* tty_posix_output(TtyState* tty) {
    return g_posix_outputs[tty - g_pairs];
}

static inline int ttyd_uses_posix_out(const TtyState* tty) {
    return tty && !tty->uart && tty_owner((TtyState*)tty)->posix != 0;
}

static inline uint32_t ttyd_output_count(const TtyState* tty) {
    if (!tty) return 0;
    return ttyd_uses_posix_out(tty)
        ? tty_owner((TtyState*)tty)->posix_output_count
        : tty->output.count;
}

static inline uint32_t ttyd_output_capacity(const TtyState* tty) {
    return ttyd_uses_posix_out(tty)
        ? TTYD_POSIX_OUTPUT_CAPACITY : NEVA_TTY_OUTPUT_CAPACITY;
}

static inline void ttyd_output_clear(TtyState* tty) {
    if (!tty) return;
    tty->output.head = 0;
    tty->output.count = 0;
    TtyOwnership* owner = tty_owner(tty);
    owner->posix_output_head = 0;
    owner->posix_output_count = 0;
}

static inline uint64_t uptime_ms(void) {
    return sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);
}

static inline void tty_state_changed(TtyState* tty) {
    uint32_t ev = (tty && !tty->uart && tty_owner(tty)->state_event)
        ? tty_owner(tty)->state_event : g_state_event;
    (void)sys_event_signal(ev, 8);
}

void ttyd_audit_log(int warn, const char* event, uint32_t pid, uint32_t uid,
                    uint64_t terminal_id, const char* status);

// main.c
void ttyd_expire_master_leases(uint64_t now);
void ttyd_check_uart_leader(void);

// line_discipline.c
int ttyd_input_pop(TtyState* tty, uint8_t* byte);
uint32_t ttyd_input_pop_bulk(TtyState* tty, uint8_t* dst, uint32_t max_count,
                             uint8_t* record_end_out, uint8_t* eof_out);
int ttyd_output_pop(TtyState* tty, uint8_t* byte);
uint32_t ttyd_output_pop_bulk(TtyState* tty, uint8_t* dst, uint32_t max_count);
NevaStatus ttyd_write_output(TtyState* tty, const uint8_t* bytes,
                             uint32_t count);
void ttyd_signal_foreground(TtyState* tty, uint32_t signal_number);
NevaStatus ttyd_input_byte(TtyState* tty, uint8_t byte);
NevaStatus ttyd_input(TtyState* tty, const uint8_t* bytes, uint32_t count);
void ttyd_drain_input_batch(TtyState* tty, const uint8_t* bytes, uint32_t count);
int64_t ttyd_input_posix_master(TtyState* tty, const uint8_t* bytes,
                                uint32_t count);
void ttyd_attach_session_leader(TtyOwnership* owner, uint32_t leader);
void ttyd_detach_session(TtyState* tty, int signal_leader);
void ttyd_hangup(TtyState* tty);
void ttyd_init(TtyState* tty, uint64_t terminal_id, int uart);

// controller.c
TtyState* ttyd_for_invocation(const NevaServiceInvocation* call, int master);
uint32_t ttyd_mint_slave(uint64_t object_id, int client, uint32_t access);
uint32_t ttyd_mint_master(uint64_t object_id);
NevaStatus ttyd_reply_handle(const NevaServiceInvocation* call,
                             uint32_t handle);
void ttyd_reply_state_event(const NevaServiceInvocation* call, TtyState* tty);
void ttyd_reply_metadata(const NevaServiceInvocation* call, TtyState* tty,
                         int master);
NevaStatus ttyd_caller_group(const NevaServiceInvocation* call,
                             NevaProcessGroupInfoV1* info);
NevaStatus ttyd_caller_identity(const NevaServiceInvocation* call,
                                NevaProcessInfoV1* info);
void ttyd_serve_controller(const NevaServiceInvocation* call);

// master.c
void ttyd_serve_master(const NevaServiceInvocation* call);

// slave.c
void ttyd_serve_slave(const NevaServiceInvocation* call);
