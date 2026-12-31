#include "nsh_internal.h"

// Split only the outer recovery-shell command line. Quotes group one argument
// and are removed; their contents remain opaque for the launched program.
int nsh_split_arguments(char* input, char* arguments[], int capacity) {
    int count = 0;
    char* read = input;
    char* write = input;
    while (*read) {
        while (*read == ' ') read++;
        if (!*read) break;
        if (count == capacity) return -1;

        arguments[count++] = write;
        char quote = '\0';
        while (*read) {
            char character = *read++;
            if (quote) {
                if (character == quote) quote = '\0';
                else *write++ = character;
            } else if (character == '\'' || character == '"') {
                quote = character;
            } else if (character == ' ') {
                break;
            } else if (character == '\\' && *read) {
                *write++ = *read++;
            } else {
                *write++ = character;
            }
        }
        if (quote) return -1;
        *write++ = '\0';
    }
    return count;
}

uint32_t nsh_catalog(void) {
    static uint32_t g_catalog;
    if (g_catalog) return g_catalog;
    NevaStartupHandleV1 record;
    if (neva_startup_find("catalog", &record) == NEVA_STATUS_OK) {
        g_catalog = record.handle;
    }
    return g_catalog;
}

uint32_t nsh_own_group(void) {
    uint32_t catalog = nsh_catalog();
    for (uint32_t attempt = 0; attempt < 200; attempt++) {
        NevaServiceResult result = sys_service_call(
            catalog, SESSION_CONTROL_RPC_DUP_OWN_GROUP,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        if (result.status == NEVA_STATUS_OK) return result.handle;
        if (result.status != NEVA_STATUS_PEER_RESTARTED
            && result.status != NEVA_STATUS_PEER_CLOSED
            && result.status != NEVA_STATUS_WOULD_BLOCK) {
            return 0;
        }
        uint64_t delay_ms = attempt < 4U ? 1U
            : (attempt < 8U ? 2U : (attempt < 16U ? 5U : 10U));
        sys_sleep(delay_ms);
    }
    return 0;
}

int nsh_group_signal(uint32_t group, uint32_t signal_number) {
    NevaProcessGroupInfoV1 info;
    if (!group
        || (NevaStatus)(int64_t)sys_rpc(
               group, PROCESS_GROUP_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    return (NevaStatus)(int64_t)sys_rpc(
        group, PROCESS_GROUP_RPC_SIGNAL, signal_number, info.generation)
        == NEVA_STATUS_OK ? 0 : -1;
}

void nsh_consume_continued(const ShellJob* job) {
    (void)sys_wait_capability(
        job->process, WAIT_REPORT_CONTINUED | WAIT_NOHANG,
        NEVA_DEADLINE_INFINITE);
}

int nsh_job_slot(ShellJob jobs[SHELL_JOB_MAX]) {
    for (int i = 0; i < SHELL_JOB_MAX; i++) {
        if (!jobs[i].process) return i;
    }
    return -1;
}

void nsh_job_close(ShellJob* job) {
    if (job->process) (void)sys_handle_close(job->process);
    if (job->group) (void)sys_handle_close(job->group);
    memset(job, 0, sizeof(*job));
}

void nsh_job_print(int slot, const ShellJob* job) {
    neva_print("[");
    neva_print_int((uint64_t)slot + 1U);
    neva_print("] ");
    neva_print(job->stopped ? "stopped " : "running ");
    neva_println(job->command);
}

void nsh_jobs_reap(ShellJob jobs[SHELL_JOB_MAX]) {
    for (int i = 0; i < SHELL_JOB_MAX; i++) {
        if (!jobs[i].process) continue;
        NevaWaitResult result = sys_wait_capability(
            jobs[i].process,
            WAIT_REPORT_EXITED | WAIT_REPORT_STOPPED
                | WAIT_REPORT_CONTINUED | WAIT_NOHANG,
            NEVA_DEADLINE_INFINITE);
        if (result.status != NEVA_STATUS_OK) continue;
        if (result.kind == WAIT_KIND_EXITED) {
            neva_print("[");
            neva_print_int((uint64_t)i + 1U);
            neva_print("] done ");
            neva_println(jobs[i].command);
            nsh_job_close(&jobs[i]);
        } else if (result.kind == WAIT_KIND_STOPPED) {
            jobs[i].stopped = 1;
        } else if (result.kind == WAIT_KIND_CONTINUED) {
            jobs[i].stopped = 0;
        }
    }
}

int nsh_wait_foreground(ShellJob* job, uint32_t shell_group,
                        int* exit_status) {
    uint32_t tty = neva_tty_handle();
    if (neva_tty_set_foreground(tty, job->group) != NEVA_STATUS_OK) return -1;
    if (job->stopped) {
        if (nsh_group_signal(job->group, SIGCONT) < 0) {
            (void)neva_tty_set_foreground(tty, shell_group);
            return -1;
        }
        nsh_consume_continued(job);
        job->stopped = 0;
    }
    NevaWaitResult waited = sys_wait_capability(
        job->process, WAIT_REPORT_EXITED | WAIT_REPORT_STOPPED,
        NEVA_DEADLINE_INFINITE);
    NevaStatus restore = neva_tty_set_foreground(tty, shell_group);
    if (waited.status != NEVA_STATUS_OK || restore != NEVA_STATUS_OK) return -1;
    if (waited.kind == WAIT_KIND_STOPPED) {
        job->stopped = 1;
        return 1;
    }
    if (exit_status) *exit_status = waited.exit_status;
    nsh_job_close(job);
    return 0;
}

int nsh_job_index(const char* text) {
    if (!text || text[0] < '1' || text[0] > '8' || text[1] != '\0') return -1;
    return text[0] - '1';
}
