#include "nsh_internal.h"

void main(int argc, char* argv[]) {
    if (argc == 1 && strcmp(argv[0], "sshd-launch") == 0) {
        nsh_launch_sshd();
    }
    if (argc == 1 && strcmp(argv[0], "waylandd-launch") == 0) {
        nsh_launch_waylandd();
    }
    if (argc == 1 && strcmp(argv[0], "pkgd-launch") == 0) {
        nsh_launch_pkgd();
    }
    if (argc == 1 && strcmp(argv[0], "ly-launch") == 0) {
        nsh_launch_ly();
    }
    if (argc == 2 && strcmp(argv[1], "c7-exec-probe") == 0) {
        sys_exit(0);
    }
    if (argc == 2 && strcmp(argv[1], "c8-job-probe") == 0) {
        // The probe blocks in the same terminal read path as an interactive
        // program.  QEMU drives ^Z, bg, SIGTTIN, fg, and ^C through ttyd.
        for (;;) (void)neva_getc();
    }
    NevaStartupHandleV1 root_record;
    // A job-control shell must reclaim the terminal while it is background.
    (void)sys_sigaction(SIGTTOU, SIG_IGN);
    NevaStartupHandleV1 system_record;
    uint32_t root = neva_startup_find("fs.root", &root_record) == NEVA_STATUS_OK
        ? root_record.handle : NEVA_INVALID_HANDLE;
    uint32_t system = neva_startup_find("system", &system_record)
            == NEVA_STATUS_OK ? system_record.handle : NEVA_INVALID_HANDLE;
    // These assertions describe the initial session leader and BootBundle
    // executable. An installed nsh is an ordinary child with a pager image.
    if (argc == 0) {
        if (nsh_check_user_catalog() < 0) {
            neva_log_err("USER_CATALOG: FAIL");
            sys_exit(1);
        }
        if (nsh_check_session_manager() < 0) {
            neva_log_err("LIBSILT_MANAGER: FAIL");
            sys_exit(1);
        }
        neva_log_ok("LIBSILT_MANAGER: scoped POSIX subset PASS");
        int fork_exec_status = nsh_test_fork_exec();
        if (fork_exec_status < 0) {
            neva_log_err("FORK_EXEC: FAIL");
            sys_exit(1);
        }
        neva_log_ok("FORK_EXEC: inherited/preserved membership PASS");
        neva_log_ok("USER_CATALOG: own-only lookup/no manager authority PASS");
    }
    uint32_t shell_group = nsh_own_group();
    uint32_t shell_tty = neva_tty_handle();
    if (!shell_group || !shell_tty
        || neva_tty_set_foreground(shell_tty, shell_group) != NEVA_STATUS_OK
        || nsh_test_tty_authority(shell_tty, shell_group) < 0) {
        neva_log_err("SHELL_JOBS: FAIL terminal/group bootstrap");
        sys_exit(1);
    }
    neva_log_ok("TTY_AUTHORITY: rights/type/generation rejection PASS");
    neva_log_ok("SHELL_JOBS: foreground/background terminal control PASS");
    uint32_t passwd = nsh_resolve(
        root, "/etc/passwd", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    uint32_t shadow = nsh_resolve(
        root, "/etc/shadow", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ);
    if (!passwd || shadow) {
        if (passwd) (void)sys_handle_close(passwd);
        if (shadow) (void)sys_handle_close(shadow);
        neva_log_err("SESSION_FILESYSTEM: FAIL secret view");
        sys_exit(1);
    }
    (void)sys_handle_close(passwd);
    neva_log_ok("SESSION_FILESYSTEM: passwd visible/shadow denied PASS");

    ShellJob jobs[SHELL_JOB_MAX] = { 0 };
    if (argc == 0) {
        NevaStartupHandleV1 ready;
        if (neva_startup_find("boot.ready", &ready) == NEVA_STATUS_OK) {
            NevaStatus status;
            do {
                status = sys_event_wait(ready.handle, NEVA_DEADLINE_INFINITE, 0);
            } while (status == NEVA_STATUS_INTERRUPTED);
            // The readiness capability is bootstrap-only, not application state.
            (void)sys_handle_close(ready.handle);
            if (status == NEVA_STATUS_OK) {
                nsh_start_session(root, shell_group, jobs);
            } else {
                neva_log_warn("nsh: boot readiness failed; recovery console available");
            }
        }
    }

    neva_print("\n======================\n");
    neva_print("d8b   db .d8888. db   db\n");
    neva_print("888o  88 88'  YP 88   88\n");
    neva_print("88V8o 88 `8bo.   88ooo88\n");
    neva_print("88 V8o88   `Y8b. 88~~~88\n");
    neva_print("88  V888 db   8D 88   88\n");
    neva_print("VP   V8P `8888Y' YP   YP\n");
    neva_println("");
    neva_println("neva shell (nsh) version 1.0");
    neva_println("");
    neva_println("======================");

    char buffer[128];
    int last_status = 0;
    while (1) {
        nsh_jobs_reap(jobs);
        // User-aware prompt
        uint16_t euid = neva_geteuid();
        if (euid == 0) {
            neva_print("# ");
        } else {
            char prompt[24];
            int_to_str_buf(euid, prompt, sizeof(prompt));
            size_t prompt_length = strlen(prompt);
            prompt[prompt_length++] = '$';
            prompt[prompt_length++] = ' ';
            prompt[prompt_length] = '\0';
            neva_print(prompt);
        }
        int len = neva_readline(buffer, sizeof(buffer));
        if (len < 0) {
            sys_sleep(50);
            continue;
        }
        if (len == 0) continue;

        char* tokens[SHELL_ARGUMENT_MAX];
        int ntokens = nsh_split_arguments(
            buffer, tokens, SHELL_ARGUMENT_MAX);
        if (ntokens <= 0) {
            if (ntokens < 0) neva_println("nsh: invalid argument quoting");
            continue;
        }
        int background = ntokens > 1
            && strcmp(tokens[ntokens - 1], "&") == 0;
        if (background) ntokens--;
        if (ntokens == 0) continue;

        if (strcmp(tokens[0], "help") == 0) {
            neva_println("Built-ins: help, about, ls [path], cat <file>, chmod, mkdir, chown,");
            neva_println("  jobs, fg <job>, bg <job>, status, kbdstat, vmo-test, c9bench, exit");
            neva_println("External: cp, rm, mv, touch, ln, ps, meminfo, kmsg, uname, sleep,");
            neva_println("  hostname, id, whoami, passwd, su, adduser, echo, ...");
        }
        else if (strcmp(tokens[0], "about") == 0) {
            neva_println("nsh: neva shell v1.0");
        }
        else if (strcmp(tokens[0], "ls") == 0) {
            neva_println("ls: remote enumeration is not available yet");
        }
        else if (strcmp(tokens[0], "cat") == 0 && ntokens > 1) {
            if (nsh_cat(root, tokens[1]) < 0) neva_println("File not found.");
        }
        else if (strcmp(tokens[0], "exit") == 0) {
            neva_println("Goodbye.");
            sys_exit(0);
        }
        else if (strcmp(tokens[0], "jobs") == 0) {
            for (int i = 0; i < SHELL_JOB_MAX; i++) {
                if (jobs[i].process) nsh_job_print(i, &jobs[i]);
            }
        }
        else if (strcmp(tokens[0], "status") == 0) {
            neva_print("status=");
            neva_print_int((uint64_t)(uint32_t)last_status);
            neva_putc('\n');
        }
        else if ((strcmp(tokens[0], "fg") == 0
                  || strcmp(tokens[0], "bg") == 0) && ntokens > 1) {
            int slot = nsh_job_index(tokens[1]);
            if (slot < 0 || !jobs[slot].process) {
                neva_println("job not found");
            } else if (strcmp(tokens[0], "bg") == 0) {
                if (nsh_group_signal(jobs[slot].group, SIGCONT) == 0) {
                    nsh_consume_continued(&jobs[slot]);
                    jobs[slot].stopped = 0;
                    nsh_job_print(slot, &jobs[slot]);
                }
            } else {
                int waited = nsh_wait_foreground(
                    &jobs[slot], shell_group, NULL);
                if (waited == 1) nsh_job_print(slot, &jobs[slot]);
            }
        }
        else if (strcmp(tokens[0], "chmod") == 0 && ntokens > 2) {
            neva_println("chmod: outside this shell's state grant");
        }
        else if (strcmp(tokens[0], "mkdir") == 0 && ntokens > 1) {
            neva_println("mkdir: outside this shell's state grant");
        }
        else if (strcmp(tokens[0], "chown") == 0 && ntokens > 3) {
            neva_println("chown: outside this shell's state grant");
        }
        else if (strcmp(tokens[0], "kbdstat") == 0) {
            uint64_t info[SYSTEM_INPUT_STATS_WORDS] = { 0 };
            uint64_t count = sys_rpc(system, SYSTEM_RPC_INPUT_STATS,
                                     (uint64_t)info, 0);
            if (count != SYSTEM_INPUT_STATS_WORDS) {
                neva_println("input statistics unavailable");
                continue;
            }
            neva_print("irq=");
            neva_print_int(info[0]);
            neva_print(" keys=");
            neva_print_int(info[1]);
            neva_print(" devices=");
            neva_print_int(info[2]);
            neva_print(" spi=");
            neva_print_int(info[3]);
            neva_print(" transport=");
            neva_print_int(info[4]);
            neva_print("\nused_drv=");
            neva_print_int(info[5]);
            neva_print(" used_dev=");
            neva_print_int(info[6]);
            neva_print(" failed=");
            neva_print_int(info[7]);
            neva_print("\n");
        }
        else if (strcmp(tokens[0], "vmo-test") == 0) {
            neva_println(nsh_test_vmo_contract() == 0
                ? "VMO_TEST: PASS" : "VMO_TEST: FAIL");
        }
        else if (strcmp(tokens[0], "c7-manager-test") == 0) {
            neva_println(nsh_check_session_manager() == 0
                ? "MANAGER_SURFACE: restart-stable calls PASS"
                : "MANAGER_SURFACE: FAIL");
        }
        else if (strcmp(tokens[0], "c9bench") == 0) {
            if (neva_item_c_benchmark(root) < 0) {
                neva_println("VM_DIAGNOSTICS: FAIL workload");
            }
        }
        else {
            // Fallback: try to spawn as external binary via /bin/<name>
            char argv_buf[SHELL_ARGUMENT_BYTES_MAX];
            size_t pos = 0;
            int complete = 1;
            for (int i = 0; i < ntokens; i++) {
                size_t token_length = strlen(tokens[i]) + 1U;
                if (token_length > sizeof(argv_buf) - pos) {
                    complete = 0;
                    break;
                }
                memcpy(argv_buf + pos, tokens[i], token_length);
                pos += token_length;
            }
            if (!complete) {
                neva_println("nsh: argument vector too large");
                last_status = 126;
                continue;
            }

            int status = nsh_exec(
                root, tokens[0], argv_buf, pos, (uint16_t)ntokens,
                background, shell_group, jobs);
            if (status < 0) {
                neva_print("Unknown: ");
                neva_println(tokens[0]);
                last_status = 127;
            } else {
                last_status = status;
            }
        }
    }
}
