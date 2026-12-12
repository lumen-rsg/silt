#include "sessiond_internal.h"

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

uint32_t sessiond_duplicate_tty_state_event(uint32_t tty) {
    NevaServiceResult result = sys_service_call(
        tty, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.handle : 0;
}

int sessiond_restore_tty_after_restart(uint32_t tty,
                                     uint32_t* state_event) {
    if (!state_event) return -1;
    NevaStatus status = *state_event
        ? sys_event_wait(*state_event, 0, EVENT_WAIT_NONBLOCK | EVENT_WAIT_PEEK)
        : NEVA_STATUS_PEER_RESTARTED;
    // This is a lifecycle observer, not a terminal reader. Consuming a shared
    // readiness token here can strand input between the reader's query/wait.
    if (status == NEVA_STATUS_OK || status == NEVA_STATUS_WOULD_BLOCK) return 0;
    if (status != NEVA_STATUS_PEER_RESTARTED
        && status != NEVA_STATUS_PEER_CLOSED
        && status != NEVA_STATUS_CANCELLED) return -1;
    if (*state_event) (void)sys_handle_close(*state_event);
    *state_event = 0;
    status = neva_tty_set_foreground(tty, g_foreground_group);
    // If the old foreground exited, allow the queued shell request to return
    // ownership to its live group. Keep the UART closed until that succeeds.
    if (status == NEVA_STATUS_STALE || status == NEVA_STATUS_INVALID_ARGUMENT
        || status == NEVA_STATUS_PEER_RESTARTED) return 0;
    if (status != NEVA_STATUS_OK) return -1;
    *state_event = sessiond_duplicate_tty_state_event(tty);
    if (!*state_event) return -1;
    neva_println("C8_TTY_RESTART: foreground authority restored PASS");
    return 1;
}

static NevaStatus foreground_change_access(uint32_t job_control, uint64_t session_id, uint32_t pid) {
    NevaProcessGroupInfoV1 foreground;
    if (g_foreground_group
        && (NevaStatus)(int64_t)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_QUERY,
               (uintptr_t)&foreground, sizeof(foreground)) == NEVA_STATUS_OK
        && (NevaStatus)(int64_t)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_CONTAINS_PROCESS,
               pid, foreground.generation) == NEVA_STATUS_OK) return NEVA_STATUS_OK;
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
    uint32_t handles[2] = { watcher->exit_event, watcher->stop_event };
    NevaStatus status = sys_event_wait_any(
        handles, 2U, NEVA_DEADLINE_INFINITE, 0);
    if (!__atomic_load_n(&watcher->stopping, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&watcher->exit_status, (int32_t)status, __ATOMIC_RELEASE);
        __atomic_store_n(&watcher->exited, 1U, __ATOMIC_RELEASE);
        if (watcher->wake_event) {
            (void)sys_event_signal(watcher->wake_event, 1);
        }
    }
    __atomic_store_n(&watcher->done, 1U, __ATOMIC_RELEASE);
    sys_thread_exit(0, 0, 0);
}

int sessiond_watcher_init(SessionExitWatcher* watcher) {
    if (!watcher) return -1;
    *watcher = (SessionExitWatcher){ 0 };
    watcher->wake_event = sys_event_create(0, UINT64_MAX);
    watcher->stop_event = sys_event_create(0, UINT64_MAX);
    if (!watcher->wake_event || !watcher->stop_event) {
        sessiond_watcher_stop(watcher);
        return -1;
    }
    return 0;
}

int sessiond_watcher_start(SessionExitWatcher* watcher, uint32_t exit_event,
                           uint8_t* stack, size_t stack_size) {
    if (!watcher || !exit_event || !stack || stack_size < 4096U) return -1;
    watcher->exit_event = exit_event;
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

void sessiond_watcher_stop(SessionExitWatcher* watcher) {
    if (!watcher) return;
    if (watcher->started) {
        __atomic_store_n(&watcher->stopping, 1U, __ATOMIC_RELEASE);
        if (watcher->stop_event) (void)sys_event_signal(watcher->stop_event, 1);
        while (!__atomic_load_n(&watcher->done, __ATOMIC_ACQUIRE)) {
            sys_yield();
        }
        watcher->started = 0U;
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
            status = tty ? neva_tty_set_foreground(tty, retained) : NEVA_STATUS_NOT_FOUND;
        }
        if (status == NEVA_STATUS_OK) {
            if (g_foreground_group) (void)sys_handle_close(g_foreground_group);
            g_foreground_group = retained;
            retained = 0;
        }
        if (retained) (void)sys_handle_close(retained);
        if (call.handle) (void)sys_handle_close(call.handle);
        if (call.second_handle) (void)sys_handle_close(call.second_handle);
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
        if (!inherited) status = NEVA_STATUS_BAD_STATE;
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
        }
        if (inherited) (void)sys_handle_close(inherited);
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
            }
        }
        NevaStatus reply = sys_service_reply(
            binding, call.invocation, (uint64_t)(int64_t)status, job_group);
        if (job_group && reply != NEVA_STATUS_OK) {
            (void)sys_handle_close(job_group);
        }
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
        if (!inherited) status = NEVA_STATUS_BAD_STATE;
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
        }
        if (inherited) (void)sys_handle_close(inherited);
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
        }
        if (target_group) (void)sys_handle_close(target_group);
        (void)sys_service_reply(
            binding, call.invocation, (uint64_t)(int64_t)status, 0);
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
        return call.method == SESSION_CONTROL_RPC_KILLPG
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

