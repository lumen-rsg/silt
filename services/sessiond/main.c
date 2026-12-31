#include "sessiond_internal.h"

uint32_t g_foreground_group;
uint32_t g_foreground_group_gen;
uint32_t g_tty_controller;
int g_sessiond_selftest = SILT_SESSIOND_SELFTEST;

void main(int argc, char* argv[]) {
    if (argc >= 1 && strcmp(argv[0], "sshd") == 0) {
        sessiond_run_sshd_service();
    }
    int ly_mode = (argc >= 1 && strcmp(argv[0], "ly") == 0);
    if (argc >= 1 && strcmp(argv[0], "selftest") == 0) {
        g_sessiond_selftest = 1;
    }
    uint32_t factory = sessiond_startup_handle(
        "factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    uint32_t executable = sessiond_startup_handle("session.exec", NEVA_OBJECT_TYPE_FILE);
    uint32_t console = sessiond_startup_handle("console", 0);
    uint32_t ready = sessiond_startup_handle("boot.ready", NEVA_OBJECT_TYPE_EVENT);
    uint32_t system = sessiond_startup_handle("system", 0);
    uint32_t root = sessiond_startup_handle(
        "fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    uint32_t auth = sessiond_startup_handle("auth", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t auth_autologin = sessiond_startup_handle(
        "auth.autologin", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t proof = sessiond_startup_handle(
        "autologin", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t manager_domain = sessiond_startup_handle(
        "domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    uint32_t job_control = sessiond_startup_handle(
        "job.control", NEVA_OBJECT_TYPE_JOB_CONTROL);
    uint32_t tty_control = sessiond_startup_handle(
        "tty.control", NEVA_OBJECT_TYPE_TTY_CONTROLLER);
    uint32_t tcpip = sessiond_startup_handle("tcpip", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t gpu = sessiond_startup_handle("gpu", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t audio = sessiond_startup_handle("audio", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t autologin_remote = auth_autologin ? auth_autologin : auth;
    NevaStartupHandleV1 forbidden;
    NevaDomainLimitsV1 limits = sessiond_limits(0);
    if (!factory || !executable || !console || !system || !root || !auth || !ready
        || !proof || !manager_domain || !job_control || !tty_control
        || neva_startup_find("bundle", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("credential", &forbidden)
               != NEVA_STATUS_NOT_FOUND
        || (g_sessiond_selftest
            && sys_factory_create_domain(factory, &limits)
                   != NEVA_STATUS_ACCESS_DENIED)
        || sessiond_apply_autologin(autologin_remote, proof) < 0
        || neva_geteuid() != 1000) {
        neva_log_err("SESSION_MANAGER: FAIL bootstrap/auth boundary");
        sys_exit(1);
    }
    if (auth_autologin) (void)sys_handle_close(auth_autologin);
    sessiond_audit_log(system, 0, "session_start", 0, neva_geteuid(), "ok");

    NevaServiceResult tty_result = sys_service_call(
        tty_control, TTY_CONTROLLER_RPC_OPEN_UART, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (tty_result.status != NEVA_STATUS_OK || !tty_result.handle) {
        neva_log_err("SESSION_TTY: FAIL open UART");
        sys_exit(1);
    }
    uint32_t tty = tty_result.handle;
    g_tty_controller = tty_control;
    int recovery = sessiond_recover_live_session(
        job_control, manager_domain, system, tty);
    if (recovery < 0) {
        neva_log_err("MANAGER_RESTART: FAIL");
        sys_exit(1);
    }
    // A recovered session already owns its child domain. Do not allocate an
    // unused domain every time its manager is replaced.
    if (g_sessiond_selftest) {
        NevaDomainLimitsV1 critical = sessiond_limits(NEVA_DOMAIN_FLAG_CRITICAL);
        if (sys_factory_create_domain(factory, &critical)
                != NEVA_STATUS_INVALID_ARGUMENT
            || sessiond_foreign_domain_probe(factory, executable, manager_domain)
                   != NEVA_STATUS_ACCESS_DENIED) {
            neva_log_err("SESSION_MANAGER: FAIL factory scope");
            sys_exit(1);
        }
    }
    int64_t domain_result = sys_factory_create_domain(factory, &limits);
    if (domain_result <= 0 || domain_result > UINT32_MAX) {
        neva_log_err("SESSION_MANAGER: FAIL factory scope");
        sys_exit(1);
    }
    NevaServiceResult client_tty = sys_service_call(tty_control, TTY_CONTROLLER_RPC_OPEN_UART,
        NEVA_TTY_OPEN_CLIENT, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if (client_tty.status != NEVA_STATUS_OK || !client_tty.handle) sys_exit(1);
    SessionExitWatcher watcher;
    if (sessiond_watcher_init(&watcher, system) < 0) sys_exit(1);
    sessiond_install_sigterm_handler(watcher.wake_event);
    uint32_t domain = (uint32_t)domain_result;
    uint32_t port = sessiond_create_catalog(factory);
    uint32_t binding = port
        ? sessiond_bind_catalog(port, manager_domain, 1, watcher.wake_event)
        : 0;
    uint32_t catalog = port ? sessiond_mint_catalog(port) : 0;
    int64_t empty_result = domain ? (int64_t)sys_rpc(
        domain, SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT, 0, 0) : 0;
    uint64_t catalog_interface = NEVA_USER_CATALOG_INTERFACE_BASE
        + neva_geteuid();
    NevaStatus port_registration = port ? (NevaStatus)(int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_REGISTER_MANAGER_PORT, port,
        catalog_interface) : NEVA_STATUS_BAD_STATE;
    if (!port || !binding || !catalog
        || port_registration != NEVA_STATUS_OK || empty_result <= 0
        || empty_result > UINT32_MAX) {
        neva_log_err("SESSION_MANAGER: FAIL catalog/domain setup");
        sys_exit(1);
    }
    uint32_t empty_event = (uint32_t)empty_result;
    NevaStartupHandleV1 auth_record = { 0 };
    uint32_t child_auth = (neva_startup_find("auth", &auth_record) == NEVA_STATUS_OK
                           && (auth_record.rights & HANDLE_RIGHT_TRANSFER) != 0)
        ? auth : 0U;
    int64_t process_result = sessiond_spawn_shell(
        factory, executable, domain, console, system, root, catalog,
        client_tty.handle, ready, tcpip, child_auth, gpu, audio,
        ly_mode ? "ly-launch" : NULL);
    (void)sys_handle_close(client_tty.handle);
    if (process_result <= 0 || process_result > UINT32_MAX) {
        neva_log_err("SESSION_MANAGER: FAIL shell spawn");
        sys_exit(1);
    }
    uint32_t process = (uint32_t)process_result;
    int64_t exit_result = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    NevaProcessInfoV1 info;
    if (exit_result <= 0 || exit_result > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               sizeof(info)) != NEVA_STATUS_OK
        || info.euid != 1000) {
        neva_log_err("SESSION_MANAGER: FAIL child identity");
        sys_exit(1);
    }
    NevaProcessJobInfoV1 job_info;
    if (g_sessiond_selftest) {
        if ((NevaStatus)(int64_t)sys_rpc(
                process, PROCESS_RPC_QUERY_JOB_CONTROL,
                (uint64_t)(uintptr_t)&job_info, sizeof(job_info) - 1U)
                != NEVA_STATUS_INVALID_ARGUMENT
            || (NevaStatus)(int64_t)sys_rpc5(
                   process, PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info), 1)
                   != NEVA_STATUS_INVALID_ARGUMENT
            || (NevaStatus)(int64_t)sys_rpc(
                   process, PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
                   != NEVA_STATUS_OK
            || job_info.magic != NEVA_PROCESS_JOB_INFO_MAGIC
            || job_info.version != NEVA_JOB_CONTROL_ABI_VERSION
            || job_info.size != sizeof(job_info)
            || job_info.process_id != info.process_id
            || job_info.process_generation != info.generation
            || job_info.state != info.state || job_info.state_sequence == 0
            || job_info.last_transition != NEVA_PROCESS_TRANSITION_CREATED
            || job_info.job_control_id != 0 || job_info.session_id != 0
            || job_info.process_group_id != 0
            || job_info.process_group_generation != 0 || job_info.flags != 0) {
            neva_log_err("SESSION_MANAGER: FAIL child identity");
            sys_exit(1);
        }
    }

    NevaProcessGroupCreateV1 group_create = {
        .magic = NEVA_PROCESS_GROUP_CREATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(group_create),
        .leader_process_handle = process,
        .session_id = 0x100000001ULL,
    };
    int64_t group_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_CREATE_GROUP,
        (uint64_t)(uintptr_t)&group_create, sizeof(group_create));
    if (group_result <= 0 || group_result > UINT32_MAX) {
        neva_log_err("JOB_CONTROL: FAIL group creation");
        sys_exit(1);
    }
    uint32_t group = (uint32_t)group_result;
    g_foreground_group = sys_handle_dup(group,
        HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
    if (!g_foreground_group) sys_exit(1);
    NevaProcessGroupInfoV1 group_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
            != NEVA_STATUS_OK
        || group_info.process_group_id == 0 || group_info.generation == 0
        || group_info.member_count != 1
        || group_info.leader_process_id != info.process_id
        || sessiond_set_tty_foreground(tty, group, group_info.generation,
                                       group_info.session_id) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_RESUME, 0, 0) != NEVA_STATUS_OK) {
        neva_log_err("JOB_CONTROL: FAIL attach/resume");
        sys_exit(1);
    }
    g_foreground_group_gen = group_info.generation;

    if (g_sessiond_selftest) {
        int64_t process_state_event = (int64_t)sys_rpc(
            process, PROCESS_RPC_DUP_STATE_EVENT, 0, 0);
        int64_t group_state_event = (int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_DUP_STATE_EVENT, 0, 0);
        if (process_state_event <= 0 || process_state_event > UINT32_MAX
            || group_state_event <= 0 || group_state_event > UINT32_MAX
            || (NevaStatus)(int64_t)sys_rpc(
                   process, PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
                   != NEVA_STATUS_OK
            || job_info.last_transition != NEVA_PROCESS_TRANSITION_RUNNING
            || job_info.job_control_id == 0
            || job_info.session_id != group_info.session_id
            || job_info.process_group_id != group_info.process_group_id
            || job_info.process_group_generation != group_info.generation
            || (job_info.flags & (NEVA_PROCESS_JOB_FLAG_ATTACHED
                                  | NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                                  | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER))
                   != (NEVA_PROCESS_JOB_FLAG_ATTACHED
                       | NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                       | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER)) {
            neva_log_err("JOB_CONTROL: FAIL attach/resume");
            sys_exit(1);
        }

        if ((NevaStatus)(int64_t)sys_rpc(
                group, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
                group_info.generation) != NEVA_STATUS_OK) {
            neva_log_err("JOB_CONTROL: FAIL stop");
            sys_exit(1);
        }
        NevaWaitResult stopped = sys_wait_capability(
            process, WAIT_REPORT_STOPPED | WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
        if (stopped.status != NEVA_STATUS_OK || stopped.kind != WAIT_KIND_STOPPED
            || stopped.child_pid != info.process_id || stopped.exit_status != SIGSTOP
            || (NevaStatus)(int64_t)sys_rpc(
                   process, PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
                   != NEVA_STATUS_OK
            || job_info.state != NEVA_PROCESS_STOPPED
            || job_info.last_transition != NEVA_PROCESS_TRANSITION_STOPPED
            || (NevaStatus)(int64_t)sys_event_wait(
                   (uint32_t)process_state_event, 0, EVENT_WAIT_NONBLOCK)
                   != NEVA_STATUS_OK) {
            neva_log_err("JOB_CONTROL: FAIL stopped report");
            sys_exit(1);
        }
        if ((NevaStatus)(int64_t)sys_rpc(
                group, PROCESS_GROUP_RPC_SIGNAL, SIGCONT,
                group_info.generation) != NEVA_STATUS_OK) {
            neva_log_err("JOB_CONTROL: FAIL continue");
            sys_exit(1);
        }
        NevaWaitResult continued = sys_wait_capability(
            group, WAIT_REPORT_CONTINUED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE);
        if (continued.status != NEVA_STATUS_OK
            || continued.kind != WAIT_KIND_CONTINUED
            || continued.child_pid != info.process_id
            || continued.exit_status != SIGCONT) {
            NevaStatus query_status = (NevaStatus)(int64_t)sys_rpc(
                process, PROCESS_RPC_QUERY_JOB_CONTROL,
                (uint64_t)(uintptr_t)&job_info, sizeof(job_info));
            if (continued.status == NEVA_STATUS_WOULD_BLOCK
                && query_status == NEVA_STATUS_OK
                && job_info.last_transition
                       == NEVA_PROCESS_TRANSITION_CONTINUED) {
                neva_log_err("JOB_CONTROL: FAIL continued report missing");
            } else {
                neva_log_err("JOB_CONTROL: FAIL continued transition");
            }
            sys_exit(1);
        }
        if ((NevaStatus)(int64_t)sys_event_wait(
                (uint32_t)process_state_event, 0, EVENT_WAIT_NONBLOCK)
                != NEVA_STATUS_OK) {
            neva_log_err("JOB_CONTROL: FAIL continued process event");
            sys_exit(1);
        }
        if ((NevaStatus)(int64_t)sys_event_wait(
                (uint32_t)group_state_event, 0, EVENT_WAIT_NONBLOCK)
                != NEVA_STATUS_OK) {
            neva_log_err("JOB_CONTROL: FAIL continued group event");
            sys_exit(1);
        }
        // SILT-H34: Close selftest event handles so they never leak.
        (void)sys_handle_close((uint32_t)process_state_event);
        (void)sys_handle_close((uint32_t)group_state_event);

        uint32_t signal_only = sys_handle_dup(
            group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL);
        NevaProcessGroupInfoV1 denied_info;
        if (!signal_only
            || (NevaStatus)(int64_t)sys_rpc(
                   signal_only, PROCESS_GROUP_RPC_QUERY,
                   (uint64_t)(uintptr_t)&denied_info, sizeof(denied_info))
                   == NEVA_STATUS_OK
            || (NevaStatus)(int64_t)sys_rpc(
                   group, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
                   group_info.generation + 1U) != NEVA_STATUS_STALE) {
            neva_log_err("JOB_CONTROL: FAIL rights/stale generation");
            sys_exit(1);
        }
        for (uint32_t cycle = 0; cycle < NEVA_PROCESS_REPORT_MAX / 2U; cycle++) {
            uint32_t stop_handle = cycle == 0 ? signal_only : group;
            if ((NevaStatus)(int64_t)sys_rpc(
                    stop_handle, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
                    group_info.generation) != NEVA_STATUS_OK
                || (NevaStatus)(int64_t)sys_rpc(
                       group, PROCESS_GROUP_RPC_SIGNAL, SIGCONT,
                       group_info.generation) != NEVA_STATUS_OK) {
                neva_log_err("JOB_CONTROL: FAIL report fill");
                sys_exit(1);
            }
        }
        if ((NevaStatus)(int64_t)sys_rpc(
                group, PROCESS_GROUP_RPC_SIGNAL, SIGSTOP,
                group_info.generation) != NEVA_STATUS_LIMIT_REACHED
            || (NevaStatus)(int64_t)sys_rpc(
                   process, PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
                   != NEVA_STATUS_OK
            || job_info.state != NEVA_PROCESS_RUNNING
            || job_info.last_transition != NEVA_PROCESS_TRANSITION_CONTINUED) {
            neva_log_err("JOB_CONTROL: FAIL report backpressure");
            sys_exit(1);
        }
        for (uint32_t report = 0; report < NEVA_PROCESS_REPORT_MAX; report++) {
            uint32_t expected_kind = (report & 1U) == 0
                ? WAIT_KIND_STOPPED : WAIT_KIND_CONTINUED;
            NevaWaitResult queued = sys_wait_capability(
                process, WAIT_REPORT_STOPPED | WAIT_REPORT_CONTINUED | WAIT_NOHANG,
                NEVA_DEADLINE_INFINITE);
            if (queued.status != NEVA_STATUS_OK || queued.kind != expected_kind) {
                neva_log_err("JOB_CONTROL: FAIL report FIFO");
                sys_exit(1);
            }
        }
        if (sys_wait_capability(
                (1U << 31) | group_info.generation,
                WAIT_REPORT_STOPPED | WAIT_NOHANG,
                NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_BAD_HANDLE) {
            neva_log_err("JOB_CONTROL: FAIL forged selector");
            sys_exit(1);
        }
        (void)sys_handle_close(signal_only);

        NevaJobControlEnumerateEntryV1 entries[4];
        NevaJobControlEnumerateV1 enumeration = {
            .magic = NEVA_JOB_CONTROL_ENUMERATE_MAGIC,
            .version = NEVA_JOB_CONTROL_ABI_VERSION,
            .size = sizeof(enumeration),
            .entries_address = (uint64_t)(uintptr_t)entries,
            .capacity = 4,
        };
        if ((NevaStatus)(int64_t)sys_rpc(
                job_control, JOB_CONTROL_RPC_ENUMERATE,
                (uint64_t)(uintptr_t)&enumeration, sizeof(enumeration))
                != NEVA_STATUS_OK
            || enumeration.count != 1
            || entries[0].process_id != info.process_id
            || entries[0].process_group_id != group_info.process_group_id
            || !entries[0].process_handle || !entries[0].group_handle) {
            neva_log_err("JOB_CONTROL: FAIL recovery enumeration");
            sys_exit(1);
        }
        (void)sys_handle_close(entries[0].process_handle);
        (void)sys_handle_close(entries[0].group_handle);
        neva_log_ok("FACTORY_SCOPE: non-root/owned-domain limits PASS");
    }
    uint32_t exit_event = (uint32_t)exit_result;
    neva_log_ok("SESSION_READY: uid-scoped manager/catalog PASS");
    if (g_sessiond_selftest) {
        neva_log_ok("PROCESS_CAPABILITY: generation/sequence query PASS");
        neva_log_ok("JOB_CONTROL: group/FIFO/rights/recovery PASS");
        neva_log_ok("UART_SESSION: foreground terminal capability PASS");
    }

    uint32_t tty_peer_stream = 0;
    uint32_t tty_state_event = 0;
    if (!sessiond_open_tty_lifecycle(tty, &tty_peer_stream, &tty_state_event)) {
        neva_log_err("SESSION_TTY: FAIL state event");
        sys_exit(1);
    }
    _Alignas(16) static uint8_t watcher_stack[8192];
    if (sessiond_watcher_start(&watcher, process, exit_event, tty_peer_stream,
                               tty_state_event, watcher_stack,
                               sizeof(watcher_stack)) < 0) {
        neva_log_err("SESSION_TTY: FAIL exit watcher");
        sys_exit(1);
    }
    int restart_manager = 0;
    while (!restart_manager
           && !__atomic_load_n(&watcher.exited, __ATOMIC_ACQUIRE)
           && !__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&watcher.tty_needs_restore, __ATOMIC_ACQUIRE)
            || !tty_state_event) {
            int restored = sessiond_restore_tty_after_restart(
                tty, &tty_peer_stream, &tty_state_event);
            if (restored < 0) {
                sessiond_watcher_stop(&watcher);
                neva_log_err("SESSION_TTY: FAIL restart recovery");
                sys_exit(1);
            }
            if (restored > 0) {
                sessiond_watcher_set_tty_lifecycle(
                    &watcher, tty_peer_stream, tty_state_event);
            }
        }
        uint64_t deadline = tty_state_event
            ? NEVA_DEADLINE_INFINITE
            : (sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0) + 100U) * 1000000ULL;
        restart_manager = sessiond_serve_catalog(
            binding, catalog, system, group, job_control, tty, &info,
            &group_info, deadline);
    }
    sessiond_watcher_stop(&watcher);
    if (restart_manager) sys_exit(77);
    if (tty_state_event) (void)sys_handle_close(tty_state_event);
    if (tty_peer_stream) (void)sys_handle_close(tty_peer_stream);

    // GAP-05: Propagate SIGHUP/SIGTERM on graceful shutdown request.
    if (__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)) {
        sessiond_audit_log(system, 0, "session_sigterm", info.process_id,
                           neva_geteuid(), "teardown");
        if (g_foreground_group) {
            NevaProcessGroupInfoV1 fg;
            if ((NevaStatus)(int64_t)sys_rpc(
                    g_foreground_group, PROCESS_GROUP_RPC_QUERY,
                    (uint64_t)(uintptr_t)&fg, sizeof(fg)) == NEVA_STATUS_OK) {
                (void)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_SIGNAL,
                              SIGHUP, fg.generation);
                (void)sys_rpc(g_foreground_group, PROCESS_GROUP_RPC_SIGNAL,
                              SIGTERM, fg.generation);
            }
        }
        (void)sys_rpc(group, PROCESS_GROUP_RPC_SIGNAL,
                      SIGHUP, group_info.generation);
        (void)sys_rpc(group, PROCESS_GROUP_RPC_SIGNAL,
                      SIGTERM, group_info.generation);
        (void)sys_rpc(domain, SERVICE_DOMAIN_RPC_TERMINATE, 0, 0);
        uint64_t now = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
        (void)sys_event_wait(empty_event, (now + 2000U) * 1000000ULL, 0);
        sys_exit(0);
    }

    NevaWaitResult exited = sys_wait_capability(
        process, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    if (exited.status != NEVA_STATUS_OK || exited.kind != WAIT_KIND_EXITED
        || exited.child_pid != info.process_id) {
        neva_log_err("JOB_CONTROL: FAIL exit wait");
        sys_exit(1);
    }

    if ((NevaStatus)(int64_t)sys_rpc(
            domain, SERVICE_DOMAIN_RPC_TERMINATE, 0, 0) != NEVA_STATUS_OK
        || sys_event_wait(empty_event, NEVA_DEADLINE_INFINITE, 0)
               != NEVA_STATUS_OK) {
        neva_log_err("SESSION_TEARDOWN: FAIL");
        sys_exit(1);
    }
    NevaDomainInfoV1 domain_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            domain, SERVICE_DOMAIN_RPC_QUERY,
            (uint64_t)(uintptr_t)&domain_info, sizeof(domain_info))
            != NEVA_STATUS_OK
        || domain_info.state != NEVA_DOMAIN_EMPTY
        || domain_info.process_count != 0) {
        neva_log_err("SESSION_TEARDOWN: FAIL accounting");
        sys_exit(1);
    }
    neva_log_ok("SESSION_TEARDOWN: capability/event cleanup PASS");
    sys_exit(0);
}
