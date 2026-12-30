#include "nsh_internal.h"

uint32_t nsh_resolve(uint32_t root, const char* path,
                     uint32_t flags, uint32_t rights) {
    uint16_t length = (uint16_t)strlen(path);
    if (!root || length == 0 || length > NEVA_FS_PATH_MAX) return 0;
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX] = { 0 };
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = length,
        .resolve_flags = flags,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, length);
    NevaServiceResult result = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*request) + length, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK ? result.handle : 0;
}

int nsh_cat(uint32_t root, const char* path) {
    uint32_t file = nsh_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    uint32_t shm = file ? sys_shm_create(4096) : 0;
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : (void*)-1;
    NevaRemoteFileInfoV1 info;
    uint32_t count = 0;
    if (file && shm && mapping != (void*)-1
        && sys_service_call(
               file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               == NEVA_STATUS_OK) {
        count = info.byte_size < 4095U ? (uint32_t)info.byte_size : 4095U;
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .data_region_handle = shm,
            .data_length = count,
        };
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer || sys_service_call(
                file, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&io,
                0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status
                != NEVA_STATUS_OK) count = 0;
        if (transfer) (void)sys_handle_close(transfer);
    }
    if (count) {
        mapping[count] = '\0';
        neva_print((char*)mapping);
        if (mapping[count - 1U] != '\n') neva_putc('\n');
    }
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    if (file) (void)sys_handle_close(file);
    return count ? 0 : -1;
}

int nsh_exec(uint32_t root, const char* name,
             const char* arguments, size_t argument_length,
             uint16_t argument_count,
             int background, uint32_t shell_group,
             ShellJob jobs[SHELL_JOB_MAX]) {
    char path[NEVA_FS_PATH_MAX + 1U];
    if (!name) return -1;
    size_t length = strlen(name);
    if (length == 0 || length > NEVA_FS_PATH_MAX) return -1;
    int has_slash = 0;
    for (size_t i = 0; i < length; i++) {
        if (name[i] == '/') {
            has_slash = 1;
            break;
        }
    }
    if (!has_slash) {
        if ((length == 1U && name[0] == '.')
            || (length == 2U && name[0] == '.' && name[1] == '.')
            || length > NEVA_FS_PATH_MAX - 5U) {
            return -1;
        }
        memcpy(path, "/bin/", 5U);
        memcpy(path + 5U, name, length + 1U);
    } else {
        // Never prepend /bin/ when name contains '/'; require an explicit
        // absolute path so relative traversal like ../tmp/prog is rejected.
        if (name[0] != '/') return -1;
        memcpy(path, name, length + 1U);
    }
    NevaStartupHandleV1 self_record;
    int use_self = strcmp(name, "shell") == 0
        && neva_startup_find("self.exec", &self_record) == NEVA_STATUS_OK;
    uint32_t file = use_self ? 0 : nsh_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
                         | HANDLE_RIGHT_METADATA_READ);
    NevaServiceResult pager = !use_self && file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    NevaServiceResult executable = use_self
        ? (NevaServiceResult){
              .status = NEVA_STATUS_OK,
              .handle = self_record.handle,
          }
        : pager.handle ? sys_service_call(
              pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
              0, 0, 0, 0, NEVA_DEADLINE_INFINITE)
          : (NevaServiceResult){ 0 };
    NevaForkResult fork_result = executable.handle
        ? sys_fork_capability() : (NevaForkResult){ .child_pid = -1 };
    if (fork_result.child_pid == 0) {
        (void)sys_kill(sys_getpid(), SIGSTOP);
        if (use_self) {
            sys_exec_handle_vector(
                executable.handle, arguments, argument_length, argument_count);
        } else {
            (void)nsh_exec_vmo_vector(
                root, executable.handle, arguments, argument_length,
                argument_count);
        }
        sys_exit(127);
    }
    int result = -1;
    if (fork_result.child_pid > 0 && fork_result.child_process_handle) {
        NevaWaitResult stopped = sys_wait_capability(
            fork_result.child_process_handle, WAIT_REPORT_STOPPED,
            NEVA_DEADLINE_INFINITE);
        uint32_t transfer = stopped.status == NEVA_STATUS_OK
            ? sys_handle_dup(
                  fork_result.child_process_handle,
                  HANDLE_RIGHT_RPC | HANDLE_RIGHT_ADMIN
                      | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER)
            : NEVA_INVALID_HANDLE;
        NevaServiceResult created = transfer ? sys_service_call(
            nsh_catalog(), SESSION_CONTROL_RPC_CREATE_JOB,
            0, 0, transfer, 0, NEVA_DEADLINE_INFINITE)
            : (NevaServiceResult){ .status = NEVA_STATUS_BAD_STATE };
        if (transfer) (void)sys_handle_close(transfer);
        int slot = created.status == NEVA_STATUS_OK && created.handle
            ? nsh_job_slot(jobs) : -1;
        if (slot >= 0) {
            jobs[slot] = (ShellJob){
                .process = fork_result.child_process_handle,
                .group = created.handle,
                .pid = (uint32_t)fork_result.child_pid,
                .stopped = 1,
            };
            size_t command_length = strlen(name);
            if (command_length >= sizeof(jobs[slot].command)) {
                command_length = sizeof(jobs[slot].command) - 1U;
            }
            memcpy(jobs[slot].command, name, command_length);
            jobs[slot].command[command_length] = '\0';
            if (background) {
                if (nsh_group_signal(jobs[slot].group, SIGCONT) == 0) {
                    nsh_consume_continued(&jobs[slot]);
                    jobs[slot].stopped = 0;
                    nsh_job_print(slot, &jobs[slot]);
                    result = 0;
                }
            } else {
                int exit_status = 0;
                int waited = nsh_wait_foreground(
                    &jobs[slot], shell_group, &exit_status);
                if (waited == 1) nsh_job_print(slot, &jobs[slot]);
                result = waited < 0 ? -1 : waited == 1 ? 0 : exit_status;
            }
            if (result < 0) {
                (void)nsh_group_signal(jobs[slot].group, SIGKILL);
                nsh_job_close(&jobs[slot]);
                created.handle = 0;
                fork_result.child_process_handle = 0;
            }
        }
        if (result < 0) {
            if (created.handle) (void)sys_handle_close(created.handle);
            (void)sys_handle_close(fork_result.child_process_handle);
        }
    }
    if (!use_self && executable.handle) (void)sys_handle_close(executable.handle);
    if (pager.handle) (void)sys_handle_close(pager.handle);
    if (file) (void)sys_handle_close(file);
    return result;
}

// The image may select a session program. This is read-only EL0 policy;
// failure returns to the already running recovery shell without respawning it.
void nsh_start_session(uint32_t root, uint32_t group,
                       ShellJob jobs[SHELL_JOB_MAX]) {
    uint32_t file = nsh_resolve(root, "/boot/session", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (!file) return;
    char command[128] = { 0 };
    NevaRemoteFileInfoV1 info;
    NevaServiceResult query = sys_service_call(file, REMOTE_FILE_RPC_QUERY,
        (uintptr_t)&info, 0, 0, sizeof(info), NEVA_DEADLINE_INFINITE);
    uint32_t shm = 0, transfer = 0;
    void* mapping = (void*)-1;
    int valid = query.status == NEVA_STATUS_OK && info.magic == NEVA_FILE_INFO_MAGIC
        && info.version == NEVA_FILESYSTEM_ABI_VERSION && info.size == sizeof(info)
        && info.uid == 0 && !(info.mode & 022U)
        && info.byte_size > 0 && info.byte_size < sizeof(command);
    if (valid) {
        shm = sys_shm_create(4096);
        mapping = shm ? sys_shm_map(shm) : (void*)-1;
        transfer = mapping != (void*)-1 ? sys_handle_dup(shm,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
        NevaFileIoV1 request = {
            .magic = NEVA_FILE_IO_MAGIC, .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(request), .data_region_handle = transfer,
            .data_length = (uint32_t)info.byte_size,
            .expected_change_generation = info.change_generation,
            .absolute_deadline_ns = NEVA_DEADLINE_INFINITE,
        };
        valid = transfer && sys_service_call(file, REMOTE_FILE_RPC_READ_AT,
            (uintptr_t)&request, 0, transfer, sizeof(request),
            NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK;
        if (valid) memcpy(command, mapping, (size_t)info.byte_size);
    }
    if (transfer) (void)sys_handle_close(transfer);
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    (void)sys_handle_close(file);
    if (valid) {
        for (size_t i = 0; i < info.byte_size; i++) {
            if (command[i] == '\n' && i == info.byte_size - 1U) command[i] = 0;
            else if (!command[i] || command[i] == '\n' || command[i] == '\r') valid = 0;
        }
    }
    char* arguments[SHELL_ARGUMENT_MAX];
    int count = valid ? nsh_split_arguments(command, arguments, SHELL_ARGUMENT_MAX) : -1;
    char bytes[SHELL_ARGUMENT_BYTES_MAX];
    size_t length = 0;
    for (int i = 0; i < count; i++) {
        size_t part = strlen(arguments[i]) + 1U;
        if (part > sizeof(bytes) - length) { count = -1; break; }
        memcpy(bytes + length, arguments[i], part);
        length += part;
    }
    int session_rc = count <= 0 ? -1 : nsh_exec(root, arguments[0], bytes, length,
            (uint16_t)count, 0, group, jobs);
    if (session_rc != 0) {
        neva_print("nsh: session startup failed (rc=");
        neva_print_int(session_rc);
        neva_println("); recovery console available");
    } else {
        neva_println("nsh: session ended; recovery console available");
    }
}

uint32_t nsh_open_exec_vmo(uint32_t root, const char* path) {
    uint32_t file = nsh_resolve(
        root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
                         | HANDLE_RIGHT_METADATA_READ);
    NevaServiceResult pager = file ? sys_service_call(
        file, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    NevaServiceResult executable = pager.handle ? sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE) : (NevaServiceResult){ 0 };
    if (pager.handle) (void)sys_handle_close(pager.handle);
    if (file) (void)sys_handle_close(file);
    return executable.status == NEVA_STATUS_OK ? executable.handle : 0;
}

void nsh_launch_ly(void) {
    NevaStartupHandleV1 ready;
    if (neva_startup_find("boot.ready", &ready) == NEVA_STATUS_OK) {
        NevaStatus status;
        do {
            status = sys_event_wait(ready.handle, NEVA_DEADLINE_INFINITE, 0);
        } while (status == NEVA_STATUS_INTERRUPTED);
        (void)sys_handle_close(ready.handle);
    }
    NevaStartupHandleV1 root_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    if (!root) sys_exit(127);

    uint32_t display_active = nsh_resolve(
        root, "/var/lib/wayland/display-active", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (display_active) {
        (void)sys_handle_close(display_active);
        uint32_t wl_term_vmo = nsh_open_exec_vmo(root, "/bin/wl-term");
        uint32_t ly_file = nsh_resolve(
            root, "/bin/ly", 0,
            HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
                | HANDLE_RIGHT_METADATA_READ);
        if (ly_file) (void)sys_handle_close(ly_file);
        if (wl_term_vmo && ly_file) {
            neva_log_ok("ly.service: launching /bin/ly on display");
            static const char* const wl_ly_env[] = {
                "XDG_RUNTIME_DIR=/var/lib/wayland",
                "WAYLAND_DISPLAY=wayland-0",
                "TERM=xterm-256color",
                "COLORTERM=truecolor",
                "PATH=/bin:/usr/bin",
                "LANG=C.UTF-8",
                "LC_ALL=C.UTF-8",
            };
            static const char wl_ly_args[] =
                "/bin/wl-term\0--replay-console\0/bin/ly";
            (void)nsh_exec_vmo_vector_env(
                root, wl_term_vmo, wl_ly_args, sizeof(wl_ly_args), 3,
                wl_ly_env, 7);
            (void)sys_handle_close(wl_term_vmo);
        } else if (wl_term_vmo) {
            (void)sys_handle_close(wl_term_vmo);
        }
    }

    static const char* const ly_env[] = {
        "TERM=xterm",
        "PATH=/bin:/usr/bin",
        "LANG=C.UTF-8",
    };
    uint32_t ly_vmo = nsh_open_exec_vmo(root, "/bin/ly");
    if (ly_vmo) {
        neva_log_ok("ly.service: launching /bin/ly");
        static const char ly_args[] = "/bin/ly";
        (void)nsh_exec_vmo_vector_env(
            root, ly_vmo, ly_args, sizeof(ly_args), 1, ly_env, 3);
        (void)sys_handle_close(ly_vmo);
    }

    neva_log_warn("ly.service: /bin/ly unavailable; falling back to /bin/sh");
    uint32_t sh_vmo = nsh_open_exec_vmo(root, "/bin/sh");
    if (sh_vmo) {
        static const char sh_args[] = "/bin/sh\0-l";
        (void)nsh_exec_vmo_vector_env(
            root, sh_vmo, sh_args, sizeof(sh_args), 2, ly_env, 3);
        (void)sys_handle_close(sh_vmo);
    }
    sys_exit(127);
}

void nsh_launch_sshd(void) {
    NevaStartupHandleV1 root_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    if (!root) sys_exit(127);

    uint32_t shadow = nsh_resolve(
        root, "/etc/shadow", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (shadow) {
        (void)sys_handle_close(shadow);
        neva_println("sshd.service: FAIL /etc/shadow unexpectedly visible");
        sys_exit(1);
    }

    // Ensure /etc/ssh exists before generating the SSH host key there
    // (never store private host keys in world-writable /tmp).
    uint32_t ssh_dir = nsh_resolve(
        root, "/etc/ssh", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ);
    if (ssh_dir) {
        (void)sys_handle_close(ssh_dir);
    } else {
        uint32_t etc_dir = nsh_resolve(
            root, "/etc", NEVA_RESOLVE_FLAG_DIRECTORY,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
                | HANDLE_RIGHT_CREATE);
        if (etc_dir) {
            NevaDirectoryInfoV1 dinfo = { 0 };
            if (sys_service_call(
                    etc_dir, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dinfo,
                    0, 0, sizeof(dinfo), NEVA_DEADLINE_INFINITE).status
                    == NEVA_STATUS_OK) {
                _Alignas(8) uint8_t payload[sizeof(NevaFsMutationV1) + 3U] = { 0 };
                NevaFsMutationV1* req = (NevaFsMutationV1*)payload;
                *req = (NevaFsMutationV1){
                    .magic = NEVA_MUTATION_MAGIC,
                    .version = NEVA_FILESYSTEM_ABI_VERSION,
                    .size = sizeof(*req),
                    .name_offset = sizeof(*req),
                    .name_length = 3U,
                    .kind = NEVA_FS_KIND_DIRECTORY,
                    .requested_rights = HANDLE_RIGHT_METADATA_READ,
                    .mode = 0755U,
                    .expected_directory_generation = dinfo.directory_generation,
                };
                memcpy(payload + sizeof(*req), "ssh", 3U);
                NevaServiceResult created = sys_service_call(
                    etc_dir, DIRECTORY_RPC_CREATE, (uint64_t)(uintptr_t)payload,
                    0, 0, sizeof(*req) + 3U, NEVA_DEADLINE_INFINITE);
                if (created.handle) (void)sys_handle_close(created.handle);
            }
            (void)sys_handle_close(etc_dir);
        }
    }

    uint32_t existing_key = nsh_resolve(
        root, "/etc/ssh/ssh_host_ed25519_key", 0,
        HANDLE_RIGHT_METADATA_READ);
    if (existing_key) {
        (void)sys_handle_close(existing_key);
    } else {
        uint32_t keygen_vmo = nsh_open_exec_vmo(root, "/bin/ssh-keygen");
        if (!keygen_vmo) {
            neva_println("sshd.service: FAIL open /bin/ssh-keygen");
            sys_exit(127);
        }
        static const char keygen_args[] =
            "/bin/ssh-keygen\0-q\0-t\0ed25519\0-N\0\0-f\0/etc/ssh/ssh_host_ed25519_key";
        NevaForkResult forked = sys_fork_capability();
        if (forked.child_pid == 0) {
            (void)nsh_exec_vmo_vector(
                root, keygen_vmo, keygen_args, sizeof(keygen_args), 8);
            sys_exit(127);
        }
        (void)sys_handle_close(keygen_vmo);
        if (forked.child_pid <= 0 || !forked.child_process_handle) sys_exit(127);
        NevaWaitResult keygen_wait = sys_wait_capability(
            forked.child_process_handle, WAIT_REPORT_EXITED,
            NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(forked.child_process_handle);
        if (keygen_wait.status != NEVA_STATUS_OK || keygen_wait.exit_status != 0) {
            neva_println("sshd.service: FAIL ssh-keygen");
            sys_exit(1);
        }
    }

    uint32_t pub = nsh_resolve(
        root, "/etc/ssh/ssh_host_ed25519_key.pub", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    uint32_t shm = pub ? sys_shm_create(4096) : 0;
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : (void*)-1;
    NevaRemoteFileInfoV1 info;
    uint32_t count = 0;
    if (pub && shm && mapping != (void*)-1
        && sys_service_call(
               pub, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               == NEVA_STATUS_OK) {
        count = info.byte_size < 1023U ? (uint32_t)info.byte_size : 1023U;
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .data_region_handle = shm,
            .data_length = count,
        };
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer || sys_service_call(
                pub, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&io,
                0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status
                != NEVA_STATUS_OK) {
            count = 0;
        }
        if (transfer) (void)sys_handle_close(transfer);
    }
    if (count) {
        while (count > 0 && (mapping[count - 1U] == '\n' || mapping[count - 1U] == '\r')) {
            count--;
        }
        mapping[count] = '\0';
        neva_log_kv(NEVA_LOG_INFO, "SSHD_HOSTKEY: ", (const char*)mapping);
    }
    if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
    else if (shm) (void)sys_handle_close(shm);
    if (pub) (void)sys_handle_close(pub);

    uint32_t sshd_vmo = nsh_open_exec_vmo(root, "/bin/sshd");
    if (!sshd_vmo) {
        neva_log_err("sshd.service: FAIL open /bin/sshd");
        sys_exit(127);
    }
    neva_log_ok("SSHD_SERVICE: starting /bin/sshd on port 22");
    static const char sshd_args[] =
        "/bin/sshd\0-D\0-f\0/etc/ssh/sshd_config\0-h\0/etc/ssh/ssh_host_ed25519_key";
    (void)nsh_exec_vmo_vector(root, sshd_vmo, sshd_args, sizeof(sshd_args), 6);
    sys_exit(127);
}

void nsh_launch_waylandd(void) {
    NevaStartupHandleV1 root_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    if (!root) sys_exit(127);
    uint32_t weston_vmo = nsh_open_exec_vmo(root, "/bin/weston");
    if (!weston_vmo) {
        neva_log_err("waylandd.service: FAIL open /bin/weston");
        sys_exit(127);
    }
    static const char weston_args[] =
        "/bin/weston\0--no-config\0-B\0silt\0--shell=kiosk-shell.so\0-S\0wayland-0\0--log=/var/lib/wayland/weston.log";
    (void)nsh_exec_vmo_vector(
        root, weston_vmo, weston_args, sizeof(weston_args), 8);
    neva_log_err("waylandd.service: FAIL exec /bin/weston");
    sys_exit(127);
}

void nsh_launch_pkgd(void) {
    NevaStartupHandleV1 root_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    if (!root) sys_exit(127);
    uint32_t pkgd_vmo = nsh_open_exec_vmo(root, "/bin/pkgd");
    if (!pkgd_vmo) {
        neva_log_err("pkgd.service: FAIL open /bin/pkgd");
        sys_exit(127);
    }
    static const char pkgd_args[] = "/bin/pkgd";
    (void)nsh_exec_vmo_vector(
        root, pkgd_vmo, pkgd_args, sizeof(pkgd_args), 1);
    neva_log_err("pkgd.service: FAIL exec /bin/pkgd");
    sys_exit(127);
}
