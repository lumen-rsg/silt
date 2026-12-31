#include "sessiond_internal.h"

volatile uint32_t g_sessiond_sigterm;
static volatile uint32_t g_sigterm_wake_event;

static void sessiond_on_sigterm(int sig) {
    (void)sig;
    __atomic_store_n(&g_sessiond_sigterm, 1U, __ATOMIC_RELEASE);
    uint32_t wake = __atomic_load_n(&g_sigterm_wake_event, __ATOMIC_ACQUIRE);
    if (wake) (void)sys_event_signal(wake, 1);
}

void sessiond_install_sigterm_handler(uint32_t wake_event) {
    __atomic_store_n(&g_sigterm_wake_event, wake_event, __ATOMIC_RELEASE);
    (void)sys_sigaction(SIGTERM, sessiond_on_sigterm);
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

void sessiond_audit_log(uint32_t system, int warn, const char* event,
                        uint32_t pid, uint32_t uid, const char* status) {
    uint64_t ts_ms = system ? sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0) : 0ULL;
    char line[224];
    size_t pos = 0;
    line[0] = '\0';
    pos = audit_append_str(line, sizeof(line), pos, "AUDIT: ts_ms=");
    pos = audit_append_u64(line, sizeof(line), pos, ts_ms);
    pos = audit_append_str(line, sizeof(line), pos, " svc=sessiond event=");
    pos = audit_append_str(line, sizeof(line), pos, event);
    pos = audit_append_str(line, sizeof(line), pos, " pid=");
    pos = audit_append_u64(line, sizeof(line), pos, pid);
    pos = audit_append_str(line, sizeof(line), pos, " uid=");
    pos = audit_append_u64(line, sizeof(line), pos, uid);
    pos = audit_append_str(line, sizeof(line), pos, " status=");
    pos = audit_append_str(line, sizeof(line), pos, status);
    if (warn) neva_log_warn(line);
    else neva_log_info(line);
}

static int valid_session_caller(const NevaServiceInvocation* call,
                                const NevaProcessInfoV1* process_info) {
    return call->caller_pid == process_info->process_id
        && call->payload_length == 0 && call->handle == 0
        && call->second_handle == 0;
}

static int valid_session_member(const NevaServiceInvocation* call,
                                uint32_t job_control,
                                const NevaProcessGroupInfoV1* group_info) {
    if (!call || !job_control || !group_info || call->caller_pid == 0
        || call->payload_length != 0) {
        return 0;
    }
    int64_t member_group = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP,
        call->caller_pid, group_info->session_id);
    if (member_group <= 0 || member_group > UINT32_MAX) return 0;
    (void)sys_handle_close((uint32_t)member_group);
    return 1;
}

static uint32_t duplicate_member_group_admin(
        uint32_t job_control, uint32_t process_id, uint64_t session_id,
        NevaProcessGroupInfoV1* info) {
    if (!job_control || !process_id || !session_id || !info) return 0;
    int64_t selected = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP,
        process_id, session_id);
    if (selected <= 0 || selected > UINT32_MAX) return 0;
    uint32_t inspect = (uint32_t)selected;
    if ((NevaStatus)(int64_t)sys_rpc(
            inspect, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)info, sizeof(*info)) != NEVA_STATUS_OK) {
        (void)sys_handle_close(inspect);
        return 0;
    }
    int64_t recovered = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_RECOVER_GROUP,
        inspect, info->generation);
    (void)sys_handle_close(inspect);
    return recovered > 0 && recovered <= UINT32_MAX
        ? (uint32_t)recovered : 0;
}

// SILT-H41: Acquire ttyd's dedicated lifecycle-only ByteStream peer channel
// so sessiond wakes solely on ttyd crash and never on keystrokes or I/O.
int sessiond_open_tty_lifecycle(uint32_t tty, uint32_t* peer_stream,
                                uint32_t* tty_event) {
    if (!peer_stream || !tty_event) return 0;
    *peer_stream = 0;
    *tty_event = 0;
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, NEVA_TTY_EVENT_LIFECYCLE, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK || !result.handle) return 0;
    int64_t change = (int64_t)sys_rpc(
        result.handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
    if (change > 0 && change <= UINT32_MAX) {
        int64_t bits = (int64_t)sys_rpc(result.handle, BYTE_STREAM_RPC_QUERY, 0, 0);
        if (bits < 0 || ((uint64_t)bits & NEVA_BYTE_STREAM_PEER_CLOSED) != 0ULL) {
            (void)sys_handle_close((uint32_t)change);
            (void)sys_handle_close(result.handle);
            return 0;
        }
        *peer_stream = result.handle;
        *tty_event = (uint32_t)change;
        return 1;
    }
    // Defensive fallback if talking to an older ttyd returning a raw Event.
    *tty_event = result.handle;
    return 1;
}

static int tty_peer_is_dead(uint32_t peer_stream, uint32_t tty_event) {
    if (peer_stream) {
        int64_t bits = (int64_t)sys_rpc(peer_stream, BYTE_STREAM_RPC_QUERY, 0, 0);
        return bits < 0 || ((uint64_t)bits & NEVA_BYTE_STREAM_PEER_CLOSED) != 0ULL;
    }
    if (!tty_event) return 1;
    NevaStatus status = sys_event_wait(
        tty_event, 0, EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK);
    return status == NEVA_STATUS_PEER_RESTARTED
        || status == NEVA_STATUS_PEER_CLOSED
        || status == NEVA_STATUS_CANCELLED;
}

NevaStatus sessiond_set_tty_foreground(uint32_t tty, uint32_t group,
                                       uint32_t group_gen, uint64_t session_id) {
    if (!tty || !group || !group_gen || !session_id) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t transfer = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
            | HANDLE_RIGHT_TRANSFER);
    if (!transfer) return NEVA_STATUS_ACCESS_DENIED;
    NevaTtyForegroundV1 request = {
        .magic = NEVA_TTY_CONTROL_MAGIC,
        .version = NEVA_TTY_ABI_VERSION,
        .size = sizeof(request),
        .process_group_handle = transfer,
        .expected_group_generation = group_gen,
        .session_id = session_id,
    };
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_SET_FOREGROUND,
        (uint64_t)(uintptr_t)&request, 0, transfer, sizeof(request),
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(transfer);
    return result.status;
}

int sessiond_restore_tty_after_restart(uint32_t tty, uint32_t* peer_stream,
                                       uint32_t* tty_event) {
    if (!peer_stream || !tty_event) return -1;
    if ((*peer_stream || *tty_event)
        && !tty_peer_is_dead(*peer_stream, *tty_event)) {
        return 0;
    }
    if (*tty_event) (void)sys_handle_close(*tty_event);
    if (*peer_stream) (void)sys_handle_close(*peer_stream);
    *tty_event = 0;
    *peer_stream = 0;
    NevaStatus status = neva_tty_set_foreground(tty, g_foreground_group);
    // If the old foreground exited, allow the queued shell request to return
    // ownership to its live group. Keep the UART closed until that succeeds.
    if (status == NEVA_STATUS_STALE || status == NEVA_STATUS_INVALID_ARGUMENT
        || status == NEVA_STATUS_PEER_RESTARTED) return 0;
    if (status != NEVA_STATUS_OK) return -1;
    if (!sessiond_open_tty_lifecycle(tty, peer_stream, tty_event)) return -1;
    neva_log_ok("TTY_RESTART: foreground authority restored PASS");
    return 1;
}

static NevaStatus foreground_change_access(uint32_t job_control, uint64_t session_id, uint32_t pid) {
    if (g_foreground_group) {
        uint32_t gen = g_foreground_group_gen;
        if (!gen) {
            NevaProcessGroupInfoV1 foreground;
            if ((NevaStatus)(int64_t)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_QUERY,
                    (uintptr_t)&foreground, sizeof(foreground)) == NEVA_STATUS_OK) {
                gen = foreground.generation;
                g_foreground_group_gen = gen;
            }
        }
        if (gen && (NevaStatus)(int64_t)sys_rpc(
                g_foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
                pid, gen) == NEVA_STATUS_OK) {
            return NEVA_STATUS_OK;
        }
    }
    int64_t own = (int64_t)sys_rpc(job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP, pid, session_id);
    if (own <= 0 || own > UINT32_MAX) return NEVA_STATUS_ACCESS_DENIED;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc((uint32_t)own,
        PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED, pid, SIGTTOU);
    (void)sys_handle_close((uint32_t)own);
    return status == NEVA_STATUS_WOULD_BLOCK ? NEVA_STATUS_OK
        : status == NEVA_STATUS_OK ? NEVA_STATUS_INTERRUPTED : status;
}

static void sessiond_watcher_thread(uint64_t arg) {
    SessionExitWatcher* watcher = (SessionExitWatcher*)(uintptr_t)arg;
    for (;;) {
        if (__atomic_load_n(&watcher->stopping, __ATOMIC_ACQUIRE)) break;
        if (watcher->process
            && sys_event_wait(watcher->exit_event, 0,
                              EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK)
                   != NEVA_STATUS_WOULD_BLOCK) {
            NevaProcessInfoV1 pinfo;
            if ((NevaStatus)(int64_t)sys_rpc(
                    watcher->process, PROCESS_RPC_QUERY,
                    (uint64_t)(uintptr_t)&pinfo, sizeof(pinfo))
                    != NEVA_STATUS_OK
                || pinfo.state == NEVA_PROCESS_EXITED) {
                __atomic_store_n(&watcher->exit_status, (int32_t)NEVA_STATUS_OK,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&watcher->exited, 1U, __ATOMIC_RELEASE);
                if (watcher->wake_event) {
                    (void)sys_event_signal(watcher->wake_event, 1);
                }
                break;
            }
        }
        uint32_t peer_stream = __atomic_load_n(&watcher->tty_peer_stream,
                                               __ATOMIC_ACQUIRE);
        uint32_t tty_ev = __atomic_load_n(&watcher->tty_event, __ATOMIC_ACQUIRE);
        uint32_t handles[4];
        uint32_t count = 0;
        handles[count++] = watcher->exit_event;
        handles[count++] = watcher->stop_event;
        handles[count++] = watcher->reload_event;
        uint64_t deadline = NEVA_DEADLINE_INFINITE;

        // SILT-H41: Dedicated ByteStream change event never signals on TTY I/O,
        // so watcher blocks infinitely with 0 keystroke wakes and 0 Hz polling.
        if (peer_stream && tty_ev) {
            if (tty_peer_is_dead(peer_stream, tty_ev)) {
                __atomic_store_n(&watcher->tty_needs_restore, 1U,
                                 __ATOMIC_RELEASE);
                if (watcher->wake_event) {
                    (void)sys_event_signal(watcher->wake_event, 1);
                }
                (void)sys_event_wait_any(handles, count, NEVA_DEADLINE_INFINITE, 0);
                continue;
            }
            handles[count++] = tty_ev;
        } else if (tty_ev) {
            NevaStatus peek = sys_event_wait(
                tty_ev, 0, EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK);
            if (peek == NEVA_STATUS_PEER_RESTARTED
                || peek == NEVA_STATUS_PEER_CLOSED
                || peek == NEVA_STATUS_CANCELLED) {
                __atomic_store_n(&watcher->tty_needs_restore, 1U,
                                 __ATOMIC_RELEASE);
                if (watcher->wake_event) {
                    (void)sys_event_signal(watcher->wake_event, 1);
                }
                (void)sys_event_wait_any(handles, count, NEVA_DEADLINE_INFINITE, 0);
                continue;
            } else if (peek == NEVA_STATUS_WOULD_BLOCK) {
                handles[count++] = tty_ev;
            } else if (peek == NEVA_STATUS_OK && watcher->system) {
                uint64_t now = sys_rpc(watcher->system, SYSTEM_RPC_UPTIME, 0, 0);
                deadline = (now + 250U) * 1000000ULL;
            }
        }

        NevaStatus status = sys_event_wait_any(handles, count, deadline, 0);
        if (__atomic_load_n(&watcher->stopping, __ATOMIC_ACQUIRE)) break;
        if (!watcher->process && status != NEVA_STATUS_TIMED_OUT) {
            __atomic_store_n(&watcher->exit_status, (int32_t)status,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&watcher->exited, 1U, __ATOMIC_RELEASE);
            if (watcher->wake_event) {
                (void)sys_event_signal(watcher->wake_event, 1);
            }
            break;
        }
    }
    __atomic_store_n(&watcher->done, 1U, __ATOMIC_RELEASE);
    if (watcher->done_event) (void)sys_event_signal(watcher->done_event, 1);
    sys_thread_exit(0, 0, 0);
}

int sessiond_watcher_init(SessionExitWatcher* watcher, uint32_t system) {
    if (!watcher) return -1;
    *watcher = (SessionExitWatcher){ 0 };
    watcher->system = system;
    int64_t wake = sys_event_create(0, 1);
    int64_t stop = sys_event_create(0, 1);
    int64_t reload = sys_event_create(0, 1);
    int64_t done = sys_event_create(0, 1);
    if (wake <= 0 || stop <= 0 || reload <= 0 || done <= 0) {
        if (wake > 0) (void)sys_handle_close((uint32_t)wake);
        if (stop > 0) (void)sys_handle_close((uint32_t)stop);
        if (reload > 0) (void)sys_handle_close((uint32_t)reload);
        if (done > 0) (void)sys_handle_close((uint32_t)done);
        return -1;
    }
    watcher->wake_event = (uint32_t)wake;
    watcher->stop_event = (uint32_t)stop;
    watcher->reload_event = (uint32_t)reload;
    watcher->done_event = (uint32_t)done;
    return 0;
}

int sessiond_watcher_start(SessionExitWatcher* watcher, uint32_t process,
                           uint32_t exit_event, uint32_t tty_peer_stream,
                           uint32_t tty_event, uint8_t* stack,
                           size_t stack_size) {
    if (!watcher || !exit_event || !stack || stack_size < 4096U) return -1;
    watcher->process = process;
    watcher->exit_event = exit_event;
    __atomic_store_n(&watcher->tty_peer_stream, tty_peer_stream, __ATOMIC_RELEASE);
    __atomic_store_n(&watcher->tty_event, tty_event, __ATOMIC_RELEASE);
    watcher->started = 1U;
    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .entry = (uint64_t)(uintptr_t)sessiond_watcher_thread,
        .stack = (uint64_t)(uintptr_t)(stack + stack_size),
        .arg = (uint64_t)(uintptr_t)watcher,
    };
    if (sys_thread_create(&req) <= 0) {
        watcher->started = 0U;
        return -1;
    }
    return 0;
}

void sessiond_watcher_set_tty_lifecycle(SessionExitWatcher* watcher,
                                        uint32_t tty_peer_stream,
                                        uint32_t tty_event) {
    if (!watcher) return;
    __atomic_store_n(&watcher->tty_peer_stream, tty_peer_stream, __ATOMIC_RELEASE);
    __atomic_store_n(&watcher->tty_event, tty_event, __ATOMIC_RELEASE);
    __atomic_store_n(&watcher->tty_needs_restore, 0U, __ATOMIC_RELEASE);
    if (watcher->reload_event) {
        (void)sys_event_signal(watcher->reload_event, 1);
    }
}

void sessiond_watcher_stop(SessionExitWatcher* watcher) {
    if (!watcher) return;
    if (watcher->started) {
        __atomic_store_n(&watcher->stopping, 1U, __ATOMIC_RELEASE);
        if (watcher->stop_event) (void)sys_event_signal(watcher->stop_event, 1);
        while (!__atomic_load_n(&watcher->done, __ATOMIC_ACQUIRE)) {
            if (watcher->done_event) {
                (void)sys_event_wait(watcher->done_event,
                                     NEVA_DEADLINE_INFINITE, 0);
            } else {
                sys_yield();
            }
        }
        watcher->started = 0U;
    }
    if (watcher->done_event) {
        (void)sys_handle_close(watcher->done_event);
        watcher->done_event = 0;
    }
    if (watcher->reload_event) {
        (void)sys_handle_close(watcher->reload_event);
        watcher->reload_event = 0;
    }
    if (watcher->stop_event) {
        (void)sys_handle_close(watcher->stop_event);
        watcher->stop_event = 0;
    }
    if (watcher->wake_event) {
        (void)sys_handle_close(watcher->wake_event);
        watcher->wake_event = 0;
    }
}

int sessiond_serve_catalog(uint32_t binding, uint32_t catalog, uint32_t system,
                         uint32_t group, uint32_t job_control, uint32_t tty,
                         const NevaProcessInfoV1* process_info,
                         const NevaProcessGroupInfoV1* group_info,
                         uint64_t deadline) {
    (void)system;
    NevaServiceInvocation call = sys_service_recv_or_wake(binding, deadline);
    if (call.status != NEVA_STATUS_OK) return 0;
    if (call.method == SESSION_CONTROL_RPC_DUP_TTY_CONTROLLER) {
        NevaProcessGroupInfoV1 own;
        NevaStatus status = call.handle && !call.second_handle && !call.payload_length
            && !call.arg0 && !call.arg1 ? (NevaStatus)(int64_t)sys_rpc(call.handle,
                PROCESS_GROUP_RPC_QUERY, (uintptr_t)&own, sizeof(own)) : NEVA_STATUS_INVALID_ARGUMENT;
        if (status == NEVA_STATUS_OK) status = own.job_control_id == group_info->job_control_id
            ? (NevaStatus)(int64_t)sys_rpc(call.handle, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
                call.caller_pid, own.generation) : NEVA_STATUS_ACCESS_DENIED;
        NevaServiceResult result = status == NEVA_STATUS_OK
            ? sys_service_call(g_tty_controller, TTY_CONTROLLER_RPC_DUP_CLIENT,
                0, 0, 0, 0, NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ .status = status };
        status = sys_service_reply(binding, call.invocation, (uint64_t)(int64_t)result.status,
            result.handle);
        if (status != NEVA_STATUS_OK && result.handle) (void)sys_handle_close(result.handle);
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_SET_FOREGROUND) {
        NevaProcessGroupInfoV1 target;
        NevaStatus status = valid_session_member(&call, job_control, group_info)
            && call.handle && !call.second_handle && call.arg0 > 0 && call.arg0 <= UINT32_MAX
            && call.arg1 == group_info->session_id
            ? (NevaStatus)(int64_t)sys_rpc(call.handle, PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY,
                  call.arg0, call.arg1) : NEVA_STATUS_ACCESS_DENIED;
        if (status == NEVA_STATUS_OK) status = (NevaStatus)(int64_t)sys_rpc(
            call.handle, PROCESS_GROUP_RPC_QUERY, (uint64_t)(uintptr_t)&target, sizeof(target));
        if (status == NEVA_STATUS_OK
            && (target.generation != call.arg0 || target.session_id != group_info->session_id
                || target.job_control_id != group_info->job_control_id)) status = NEVA_STATUS_ACCESS_DENIED;
        if (status == NEVA_STATUS_OK) {
            status = foreground_change_access(job_control, group_info->session_id, call.caller_pid);
        }
        int64_t recovered = status == NEVA_STATUS_OK ? (int64_t)sys_rpc(
            job_control, JOB_CONTROL_RPC_RECOVER_GROUP, call.handle, target.generation) : 0;
        uint32_t retained = recovered > 0 && recovered <= UINT32_MAX ? (uint32_t)recovered : 0;
        if (status == NEVA_STATUS_OK && !retained) status = NEVA_STATUS_ACCESS_DENIED;
        if (status == NEVA_STATUS_OK) {
            status = tty
                ? sessiond_set_tty_foreground(tty, retained, target.generation,
                                              target.session_id)
                : NEVA_STATUS_NOT_FOUND;
        }
        if (status == NEVA_STATUS_OK) {
            if (g_foreground_group) (void)sys_handle_close(g_foreground_group);
            g_foreground_group = retained;
            g_foreground_group_gen = target.generation;
            retained = 0;
        }
        if (retained) (void)sys_handle_close(retained);
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
        if (status != NEVA_STATUS_OK && status != NEVA_STATUS_INTERRUPTED) {
            sessiond_audit_log(system, 1, "set_foreground", call.caller_pid,
                               call.caller_euid, "deny");
        }
        (void)sys_service_reply(binding, call.invocation, (uint64_t)(int64_t)status, 0);
        return 0;
    }
    if (call.method == NAMED_RPC_COUNT) {
        (void)sys_service_reply(binding, call.invocation, 1, 0);
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_DUP_OWN_GROUP) {
        int64_t group_result = call.payload_length == 0 && !call.handle
                && !call.second_handle && call.arg0 == 0 && call.arg1 == 0
            ? (int64_t)sys_rpc(
                  job_control, JOB_CONTROL_RPC_DUP_MEMBER_GROUP,
                  call.caller_pid, group_info->session_id)
            : NEVA_STATUS_ACCESS_DENIED;
        uint32_t duplicate = group_result > 0 && group_result <= UINT32_MAX
            ? (uint32_t)group_result : NEVA_INVALID_HANDLE;
        NevaStatus status = duplicate ? sys_service_reply(
            binding, call.invocation, NEVA_STATUS_OK, duplicate)
            : sys_service_reply(
                  binding, call.invocation,
                  (uint64_t)(int64_t)(group_result < 0
                      ? group_result : NEVA_STATUS_ACCESS_DENIED), 0);
        if (duplicate && status != NEVA_STATUS_OK) {
            (void)sys_handle_close(duplicate);
        }
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_CREATE_JOB) {
        NevaStatus status = valid_session_member(&call, job_control, group_info)
                && call.payload_length == 0 && call.handle
                && call.second_handle == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        NevaProcessInfoV1 child_info;
        if (status == NEVA_STATUS_OK
            && ((NevaStatus)(int64_t)sys_rpc(
                    call.handle, PROCESS_RPC_QUERY,
                    (uint64_t)(uintptr_t)&child_info, sizeof(child_info))
                    != NEVA_STATUS_OK
                || child_info.parent_process_id != call.caller_pid
                || (child_info.state != NEVA_PROCESS_STOPPED
                    && child_info.state != NEVA_PROCESS_SUSPENDED))) {
            status = NEVA_STATUS_ACCESS_DENIED;
        }
        NevaProcessGroupInfoV1 inherited_info;
        uint32_t inherited = status == NEVA_STATUS_OK
            ? duplicate_member_group_admin(
                  job_control, child_info.process_id,
                  group_info->session_id, &inherited_info)
            : NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK && !inherited) {
            status = NEVA_STATUS_BAD_STATE;
        }
        int left_inherited = 0;
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupMemberV1 leave = {
                .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(leave),
                .process_handle = call.handle,
                .group_handle = inherited,
                .expected_process_generation = child_info.generation,
                .expected_group_generation = inherited_info.generation,
            };
            status = (NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_LEAVE,
                (uint64_t)(uintptr_t)&leave, sizeof(leave));
            if (status == NEVA_STATUS_OK) left_inherited = 1;
        }
        uint32_t job_group = NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupCreateV1 create = {
                .magic = NEVA_PROCESS_GROUP_CREATE_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(create),
                .leader_process_handle = call.handle,
                .session_id = group_info->session_id,
            };
            int64_t result = (int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_CREATE_GROUP,
                (uint64_t)(uintptr_t)&create, sizeof(create));
            if (result > 0 && result <= UINT32_MAX) {
                job_group = (uint32_t)result;
            } else {
                status = (NevaStatus)result;
                // SC-SEC-12: Re-join inherited group on CREATE_GROUP failure
                // so the child is never orphaned outside all groups.
                if (left_inherited && inherited) {
                    NevaProcessGroupMemberV1 rejoin = {
                        .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                        .version = NEVA_JOB_CONTROL_ABI_VERSION,
                        .size = sizeof(rejoin),
                        .process_handle = call.handle,
                        .group_handle = inherited,
                        .expected_process_generation = child_info.generation,
                        .expected_group_generation = inherited_info.generation,
                    };
                    (void)sys_rpc(job_control, JOB_CONTROL_RPC_JOIN,
                                  (uint64_t)(uintptr_t)&rejoin, sizeof(rejoin));
                }
            }
        }
        if (inherited) (void)sys_handle_close(inherited);
        if (status == NEVA_STATUS_ACCESS_DENIED) {
            sessiond_audit_log(system, 1, "create_job", call.caller_pid,
                               call.caller_euid, "deny");
        }
        NevaStatus reply = sys_service_reply(
            binding, call.invocation, (uint64_t)(int64_t)status, job_group);
        if (job_group && reply != NEVA_STATUS_OK) {
            (void)sys_handle_close(job_group);
        }
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
        return 0;
    }
    if (call.method == SESSION_CONTROL_RPC_JOIN_JOB) {
        NevaStatus status = valid_session_member(&call, job_control, group_info)
                && call.payload_length == 0 && call.handle
                && !call.second_handle && call.arg0 > 0
                && call.arg0 <= UINT32_MAX && call.arg1 == 0
            ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
        NevaProcessInfoV1 child_info;
        NevaProcessGroupInfoV1 target_info;
        uint32_t target_group = status == NEVA_STATUS_OK
            ? duplicate_member_group_admin(
                  job_control, (uint32_t)call.arg0,
                  group_info->session_id, &target_info)
            : NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK
            && ((NevaStatus)(int64_t)sys_rpc(
                    call.handle, PROCESS_RPC_QUERY,
                    (uint64_t)(uintptr_t)&child_info, sizeof(child_info))
                    != NEVA_STATUS_OK
                || child_info.parent_process_id != call.caller_pid
                || child_info.state != NEVA_PROCESS_SUSPENDED
                || !target_group
                || target_info.session_id != group_info->session_id)) {
            status = NEVA_STATUS_ACCESS_DENIED;
        }
        NevaProcessGroupInfoV1 inherited_info;
        uint32_t inherited = status == NEVA_STATUS_OK
            ? duplicate_member_group_admin(
                  job_control, child_info.process_id,
                  group_info->session_id, &inherited_info)
            : NEVA_INVALID_HANDLE;
        if (status == NEVA_STATUS_OK && !inherited) {
            status = NEVA_STATUS_BAD_STATE;
        }
        int left_inherited = 0;
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupMemberV1 leave = {
                .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(leave),
                .process_handle = call.handle,
                .group_handle = inherited,
                .expected_process_generation = child_info.generation,
                .expected_group_generation = inherited_info.generation,
            };
            status = (NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_LEAVE,
                (uint64_t)(uintptr_t)&leave, sizeof(leave));
            if (status == NEVA_STATUS_OK) left_inherited = 1;
        }
        if (status == NEVA_STATUS_OK) {
            NevaProcessGroupMemberV1 join = {
                .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                .version = NEVA_JOB_CONTROL_ABI_VERSION,
                .size = sizeof(join),
                .process_handle = call.handle,
                .group_handle = target_group,
                .expected_process_generation = child_info.generation,
                .expected_group_generation = target_info.generation,
            };
            status = (NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_JOIN,
                (uint64_t)(uintptr_t)&join, sizeof(join));
            if (status != NEVA_STATUS_OK && left_inherited && inherited) {
                NevaProcessGroupMemberV1 rejoin = {
                    .magic = NEVA_PROCESS_GROUP_MEMBER_MAGIC,
                    .version = NEVA_JOB_CONTROL_ABI_VERSION,
                    .size = sizeof(rejoin),
                    .process_handle = call.handle,
                    .group_handle = inherited,
                    .expected_process_generation = child_info.generation,
                    .expected_group_generation = inherited_info.generation,
                };
                (void)sys_rpc(job_control, JOB_CONTROL_RPC_JOIN,
                              (uint64_t)(uintptr_t)&rejoin, sizeof(rejoin));
            }
        }
        if (inherited) (void)sys_handle_close(inherited);
        if (target_group) (void)sys_handle_close(target_group);
        if (status == NEVA_STATUS_ACCESS_DENIED) {
            sessiond_audit_log(system, 1, "join_job", call.caller_pid,
                               call.caller_euid, "deny");
        }
        (void)sys_service_reply(
            binding, call.invocation, (uint64_t)(int64_t)status, 0);
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
        return 0;
    }
    if (call.method >= SESSION_CONTROL_RPC_GETPGRP
        && call.method <= SESSION_CONTROL_RPC_KILLPG) {
        int64_t result = NEVA_STATUS_ACCESS_DENIED;
        if (valid_session_caller(&call, process_info)) {
            uint32_t pid = (uint32_t)call.arg0;
            uint32_t process_group = (uint32_t)call.arg1;
            if (call.method == SESSION_CONTROL_RPC_GETPGRP) {
                result = (int64_t)group_info->process_group_id;
            } else if (call.method == SESSION_CONTROL_RPC_GETPGID) {
                result = pid == 0 || pid == process_info->process_id
                    ? (int64_t)group_info->process_group_id
                    : NEVA_STATUS_NOT_FOUND;
            } else if (call.method == SESSION_CONTROL_RPC_GETSID) {
                result = pid == 0 || pid == process_info->process_id
                    ? (int64_t)group_info->session_id
                    : NEVA_STATUS_NOT_FOUND;
            } else if (call.method == SESSION_CONTROL_RPC_SETPGID) {
                result = (pid == 0 || pid == process_info->process_id)
                        && (process_group == 0
                            || process_group
                                   == (uint32_t)group_info->process_group_id)
                    ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
            } else if (call.method == SESSION_CONTROL_RPC_SETSID) {
                // The initial shell is already both group and session leader.
                result = NEVA_STATUS_ACCESS_DENIED;
            } else if ((uint32_t)call.arg0
                       == (uint32_t)group_info->process_group_id) {
                result = (int64_t)sys_rpc(
                    group, PROCESS_GROUP_RPC_SIGNAL, call.arg1,
                    group_info->generation);
            }
        }
        (void)sys_service_reply(
            binding, call.invocation, (uint64_t)result, 0);
        // SILT-H34: Only trigger forced manager restart qualification self-test
        // when SILT_SESSIOND_SELFTEST is enabled (saves 102 ms per boot).
        return g_sessiond_selftest && call.method == SESSION_CONTROL_RPC_KILLPG
            && result == NEVA_STATUS_OK;
    }
    int own = call.method == NAMED_RPC_LOOKUP
        && call.payload_length == 0 && call.arg0 == neva_geteuid();
    if (!own) {
        (void)sys_service_reply(
            binding, call.invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return 0;
    }
    uint32_t duplicate = sys_handle_dup(
        catalog, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                     | HANDLE_RIGHT_TRANSFER);
    NevaStatus status = duplicate ? sys_service_reply(
        binding, call.invocation, NEVA_STATUS_OK, duplicate)
        : NEVA_STATUS_NO_MEMORY;
    if (duplicate && status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
    return 0;
}

