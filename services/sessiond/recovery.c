#include "sessiond_internal.h"

int sessiond_recover_live_session(uint32_t job_control, uint32_t manager_domain,
                                uint32_t system, uint32_t tty) {
    NevaJobControlEnumerateEntryV1 entries[NEVA_PROCESS_GROUP_MAX_MEMBERS] = { 0 };
    NevaJobControlEnumerateV1 enumeration = {
        .magic = NEVA_JOB_CONTROL_ENUMERATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(enumeration),
        .entries_address = (uint64_t)(uintptr_t)entries,
        .capacity = NEVA_PROCESS_GROUP_MAX_MEMBERS,
    };
    if ((NevaStatus)(int64_t)sys_rpc(
            job_control, JOB_CONTROL_RPC_ENUMERATE,
            (uint64_t)(uintptr_t)&enumeration, sizeof(enumeration))
            != NEVA_STATUS_OK) {
        return -1;
    }
    if (enumeration.count == 0) return 0;

    uint32_t leader = UINT32_MAX;
    NevaProcessInfoV1 process_info;
    NevaProcessInfoV1 leader_process_info = { 0 };
    NevaProcessJobInfoV1 job_info;
    NevaProcessGroupInfoV1 group_info;
    NevaProcessGroupInfoV1 leader_group_info = { 0 };
    for (uint32_t i = 0; i < enumeration.count; i++) {
        int valid = (NevaStatus)(int64_t)sys_rpc(
                entries[i].process_handle, PROCESS_RPC_QUERY,
                (uint64_t)(uintptr_t)&process_info, sizeof(process_info))
                == NEVA_STATUS_OK
            && (NevaStatus)(int64_t)sys_rpc(
                   entries[i].process_handle,
                   PROCESS_RPC_QUERY_JOB_CONTROL,
                   (uint64_t)(uintptr_t)&job_info, sizeof(job_info))
                   == NEVA_STATUS_OK
            && (NevaStatus)(int64_t)sys_rpc(
                   entries[i].group_handle, PROCESS_GROUP_RPC_QUERY,
                   (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
                   == NEVA_STATUS_OK
            && process_info.process_id == entries[i].process_id
            && process_info.generation == entries[i].process_generation
            && job_info.process_group_id == entries[i].process_group_id
            && job_info.process_group_generation
                   == entries[i].process_group_generation
            && group_info.process_group_id == entries[i].process_group_id
            && group_info.generation == entries[i].process_group_generation;
        if (!valid) return -1;
        if ((entries[i].flags & (NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                                 | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER))
                == (NEVA_PROCESS_JOB_FLAG_GROUP_LEADER
                    | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER)) {
            leader = i;
            leader_process_info = process_info;
            leader_group_info = group_info;
        }
    }
    if (leader == UINT32_MAX
        || (g_sessiond_selftest
            && (int64_t)sys_rpc(
                   entries[leader].group_handle, PROCESS_GROUP_RPC_SIGNAL,
                   SIGCONT, entries[leader].process_group_generation)
                   != -1)) {
        return -1;
    }
    process_info = leader_process_info;
    group_info = leader_group_info;
    int64_t group_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_RECOVER_GROUP,
        entries[leader].group_handle,
        entries[leader].process_group_generation);
    int64_t port_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_DUP_MANAGER_PORT, 0, 0);
    if (group_result <= 0 || group_result > UINT32_MAX
        || port_result <= 0 || port_result > UINT32_MAX) {
        return -1;
    }
    uint32_t group = (uint32_t)group_result;
    uint32_t port = (uint32_t)port_result;
    NevaServicePortInfoV1 port_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&port_info,
            sizeof(port_info)) != NEVA_STATUS_OK) {
        return -1;
    }
    SessionExitWatcher watcher;
    if (sessiond_watcher_init(&watcher, system) < 0) return -1;
    sessiond_install_sigterm_handler(watcher.wake_event);
    uint32_t binding = sessiond_bind_catalog(
        port, manager_domain, port_info.generation, watcher.wake_event);
    uint32_t catalog = binding ? sessiond_mint_catalog(port) : 0;
    if (!binding || !catalog) {
        return -1;
    }
    NevaProcessGroupInfoV1 foreground;
    NevaServiceResult owner = sys_service_call(tty, PTY_SLAVE_RPC_GET_FOREGROUND_INFO,
        (uint64_t)(uintptr_t)&foreground, 0, 0, sizeof(foreground), NEVA_DEADLINE_INFINITE);
    if (owner.status != NEVA_STATUS_OK) return -1;
    for (uint32_t i = 0; i < enumeration.count; i++) {
        if (entries[i].process_group_id != foreground.process_group_id
            || entries[i].process_group_generation != foreground.generation
            || foreground.session_id != group_info.session_id
            || foreground.job_control_id != group_info.job_control_id) continue;
        int64_t recovered = (int64_t)sys_rpc(job_control, JOB_CONTROL_RPC_RECOVER_GROUP,
            entries[i].group_handle, foreground.generation);
        if (recovered > 0 && recovered <= UINT32_MAX) {
            g_foreground_group = (uint32_t)recovered;
            g_foreground_group_gen = foreground.generation;
        }
        break;
    }
    if (!g_foreground_group) return -1;
    uint32_t tty_peer_stream = 0;
    uint32_t tty_state_event = 0;
    if (!sessiond_open_tty_lifecycle(tty, &tty_peer_stream, &tty_state_event)) {
        return -1;
    }
    int64_t event_result = (int64_t)sys_rpc(
        entries[leader].process_handle, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    if (event_result <= 0 || event_result > UINT32_MAX) return -1;
    uint32_t exit_event = (uint32_t)event_result;
    uint32_t leader_process = entries[leader].process_handle;
    for (uint32_t i = 0; i < enumeration.count; i++) {
        if (i != leader) (void)sys_handle_close(entries[i].process_handle);
        (void)sys_handle_close(entries[i].group_handle);
    }
    neva_log_ok(
        "MANAGER_RESTART: retained generation/query-only recovery PASS");
    _Alignas(16) static uint8_t watcher_stack[8192];
    if (sessiond_watcher_start(&watcher, leader_process, exit_event,
                               tty_peer_stream, tty_state_event, watcher_stack,
                               sizeof(watcher_stack)) < 0) {
        sessiond_watcher_stop(&watcher);
        (void)sys_handle_close(leader_process);
        return -1;
    }
    while (!__atomic_load_n(&watcher.exited, __ATOMIC_ACQUIRE)
           && !__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&watcher.tty_needs_restore, __ATOMIC_ACQUIRE)
            || !tty_state_event) {
            int restored = sessiond_restore_tty_after_restart(
                tty, &tty_peer_stream, &tty_state_event);
            if (restored < 0) {
                sessiond_watcher_stop(&watcher);
                (void)sys_handle_close(leader_process);
                return -1;
            }
            if (restored > 0) {
                sessiond_watcher_set_tty_lifecycle(
                    &watcher, tty_peer_stream, tty_state_event);
            }
        }
        uint64_t deadline = tty_state_event
            ? NEVA_DEADLINE_INFINITE
            : (sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0) + 100U) * 1000000ULL;
        (void)sessiond_serve_catalog(
            binding, catalog, system, group, job_control, tty,
            &process_info, &group_info, deadline);
    }
    sessiond_watcher_stop(&watcher);
    if (__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)) {
        (void)sys_rpc(group, PROCESS_GROUP_RPC_SIGNAL,
                      SIGHUP, group_info.generation);
        (void)sys_rpc(group, PROCESS_GROUP_RPC_SIGNAL,
                      SIGTERM, group_info.generation);
    }
    NevaStatus exit_status = (NevaStatus)__atomic_load_n(
        &watcher.exit_status, __ATOMIC_ACQUIRE);
    (void)sys_handle_close(leader_process);
    (void)sys_handle_close(exit_event);
    if (tty_state_event) (void)sys_handle_close(tty_state_event);
    if (tty_peer_stream) (void)sys_handle_close(tty_peer_stream);
    if (!__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)
        && exit_status != NEVA_STATUS_OK) return -1;
    neva_log_ok("SESSION_TEARDOWN: capability/event cleanup PASS");
    sys_exit(0);
}

void sessiond_run_sshd_service(void) {
    uint32_t factory = sessiond_startup_handle(
        "factory", NEVA_OBJECT_TYPE_PROCESS_FACTORY);
    uint32_t executable = sessiond_startup_handle("session.exec", NEVA_OBJECT_TYPE_FILE);
    uint32_t console = sessiond_startup_handle("console", 0);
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
    uint32_t control = sessiond_startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    uint32_t autologin_remote = auth_autologin ? auth_autologin : auth;
    NevaStartupHandleV1 forbidden;
    NevaDomainLimitsV1 limits = sessiond_limits(0);
    if (!factory || !executable || !system || !root || !auth
        || !proof || !manager_domain || !job_control || !tty_control
        || !tcpip || !control
        || neva_startup_find("bundle", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("credential", &forbidden)
               != NEVA_STATUS_NOT_FOUND
        || sessiond_apply_autologin(autologin_remote, proof) < 0
        || neva_geteuid() != 1000) {
        neva_log_err("sshd.service: FAIL bootstrap/auth boundary");
        sys_exit(1);
    }
    if (auth_autologin) (void)sys_handle_close(auth_autologin);

    g_tty_controller = tty_control;
    int64_t domain_result = sys_factory_create_domain(factory, &limits);
    if (domain_result <= 0 || domain_result > UINT32_MAX) {
        neva_log_err("sshd.service: FAIL domain create");
        sys_exit(1);
    }
    SessionExitWatcher watcher;
    if (sessiond_watcher_init(&watcher, system) < 0) {
        neva_log_err("sshd.service: FAIL watcher init");
        sys_exit(1);
    }
    sessiond_install_sigterm_handler(watcher.wake_event);
    uint32_t domain = (uint32_t)domain_result;
    uint32_t port = sessiond_create_catalog(factory);
    uint32_t binding = port
        ? sessiond_bind_catalog(port, manager_domain, 1, watcher.wake_event)
        : 0;
    uint32_t catalog = port ? sessiond_mint_catalog(port) : 0;
    int64_t empty_result = (int64_t)sys_rpc(
        domain, SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT, 0, 0);
    uint64_t catalog_interface = NEVA_USER_CATALOG_INTERFACE_BASE
        + neva_geteuid();
    NevaStatus port_registration = port ? (NevaStatus)(int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_REGISTER_MANAGER_PORT, port,
        catalog_interface) : NEVA_STATUS_BAD_STATE;
    if (!port || !binding || !catalog
        || port_registration != NEVA_STATUS_OK || empty_result <= 0
        || empty_result > UINT32_MAX) {
        neva_log_err("sshd.service: FAIL catalog/domain setup");
        sys_exit(1);
    }
    uint32_t empty_event = (uint32_t)empty_result;
    int64_t process_result = sessiond_spawn_sshd_launcher(
        factory, executable, domain, console, system, root, catalog,
        tcpip, auth);
    if (process_result <= 0 || process_result > UINT32_MAX) {
        neva_log_err("sshd.service: FAIL launcher spawn");
        sys_exit(1);
    }
    uint32_t process = (uint32_t)process_result;
    int64_t exit_result = (int64_t)sys_rpc(
        process, PROCESS_RPC_DUP_EXIT_EVENT, 0, 0);
    NevaProcessInfoV1 info;
    if (exit_result <= 0 || exit_result > UINT32_MAX
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               sizeof(info)) != NEVA_STATUS_OK) {
        neva_log_err("sshd.service: FAIL process query");
        sys_exit(1);
    }
    NevaProcessGroupCreateV1 group_create = {
        .magic = NEVA_PROCESS_GROUP_CREATE_MAGIC,
        .version = NEVA_JOB_CONTROL_ABI_VERSION,
        .size = sizeof(group_create),
        .leader_process_handle = process,
        .session_id = 0x200000001ULL,
    };
    int64_t group_result = (int64_t)sys_rpc(
        job_control, JOB_CONTROL_RPC_CREATE_GROUP,
        (uint64_t)(uintptr_t)&group_create, sizeof(group_create));
    if (group_result <= 0 || group_result > UINT32_MAX) {
        neva_log_err("sshd.service: FAIL group creation");
        sys_exit(1);
    }
    uint32_t group = (uint32_t)group_result;
    NevaProcessGroupInfoV1 group_info;
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&group_info, sizeof(group_info))
            != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               process, PROCESS_RPC_RESUME, 0, 0) != NEVA_STATUS_OK) {
        neva_log_err("sshd.service: FAIL resume");
        sys_exit(1);
    }

    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if ((NevaStatus)sys_service_call(
            control, INITD_CONTROL_READY, startup->unit_id,
            startup->instance_generation, 0, 0,
            NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        neva_log_err("sshd.service: FAIL control ready");
        sys_exit(1);
    }

    uint32_t exit_event = (uint32_t)exit_result;
    _Alignas(16) static uint8_t sshd_watcher_stack[8192];
    if (sessiond_watcher_start(&watcher, process, exit_event, 0, 0,
                               sshd_watcher_stack,
                               sizeof(sshd_watcher_stack)) < 0) {
        neva_log_err("sshd.service: FAIL exit watcher");
        sys_exit(1);
    }
    while (!__atomic_load_n(&watcher.exited, __ATOMIC_ACQUIRE)
           && !__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)) {
        (void)sessiond_serve_catalog(
            binding, catalog, system, group, job_control, 0, &info,
            &group_info, NEVA_DEADLINE_INFINITE);
    }
    sessiond_watcher_stop(&watcher);
    if (__atomic_load_n(&g_sessiond_sigterm, __ATOMIC_ACQUIRE)) {
        (void)sys_rpc(group, PROCESS_GROUP_RPC_SIGNAL,
                      SIGTERM, group_info.generation);
        (void)sys_rpc(domain, SERVICE_DOMAIN_RPC_TERMINATE, 0, 0);
        uint64_t now = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
        (void)sys_event_wait(empty_event, (now + 2000U) * 1000000ULL, 0);
        sys_exit(0);
    }
    (void)sys_wait_capability(
        process, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
    (void)sys_rpc(domain, SERVICE_DOMAIN_RPC_TERMINATE, 0, 0);
    (void)sys_event_wait(empty_event, NEVA_DEADLINE_INFINITE, 0);
    sys_exit(1);
}

