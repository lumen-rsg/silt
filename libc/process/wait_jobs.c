#include "process_internal.h"

SiltChild g_silt_children[SILT_CHILD_MAX];
uint32_t g_silt_pipeline_group;
pid_t g_silt_pipeline_leader;
int g_silt_pipeline_active;
int g_silt_pipeline_foreground;
int g_silt_job_enabled;
int g_silt_job_foreground;

void silt_job_prepare(int group, int foreground) {
    g_silt_job_enabled = group >= 0;
    g_silt_job_foreground = foreground;
}

int silt_job_finish(int pid) {
    int index = silt_child_index(pid);
    if (index < 0) { errno = ECHILD; return -1; }
    if (g_silt_job_enabled && g_silt_job_foreground && g_silt_children[index].group) {
        // Keep the shell foreground until every suspended stage is admitted.
        // Otherwise a later fork failure leaves the prompt in a dead group.
        if (g_silt_pipeline_active) {
            g_silt_pipeline_foreground = 1;
        } else if (silt_controlling_set_foreground(g_silt_children[index].group)
                   != NEVA_STATUS_OK) {
            silt_pipeline_abort();
            errno = EIO;
            return -1;
        }
    }
    int result = g_silt_pipeline_active ? 0 : silt_pipeline_end();
    g_silt_job_enabled = 0;
    return result;
}

void silt_pipeline_begin(void) {
    if (g_silt_pipeline_active || g_silt_pipeline_group) silt_pipeline_abort();
    g_silt_pipeline_active = 1;
    g_silt_pipeline_foreground = 0;
}

int silt_pipeline_end(void) {
    if (g_silt_pipeline_foreground && g_silt_pipeline_group
        && silt_controlling_set_foreground(g_silt_pipeline_group) != NEVA_STATUS_OK) {
        silt_pipeline_abort();
        errno = EIO;
        return -1;
    }
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        SiltChild* child = &g_silt_children[index];
        if (!child->process || !child->constructing || !child->suspended) continue;
        if ((NevaStatus)(int64_t)sys_rpc(child->process, PROCESS_RPC_RESUME, 0, 0)
            != NEVA_STATUS_OK) {
            silt_pipeline_abort();
            errno = EAGAIN;
            return -1;
        }
        child->suspended = 0;
        // A resumed prefix still belongs to construction until every stage
        // starts. A later refusal must reclaim it as well as suspended peers.
    }
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        g_silt_children[index].constructing = 0;
    }
    g_silt_pipeline_foreground = 0;
    g_silt_pipeline_active = 0;
    if (g_silt_pipeline_group) (void)sys_handle_close(g_silt_pipeline_group);
    g_silt_pipeline_group = NEVA_INVALID_HANDLE;
    g_silt_pipeline_leader = 0;
    return 0;
}

void silt_pipeline_abort(void) {
    g_silt_pipeline_active = 0;
    g_silt_pipeline_foreground = 0;
    g_silt_job_enabled = 0;
    // Stop every construction member before waiting for any one member.
    // Existing jobs have cleared constructing and retain their capabilities.
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        SiltChild* child = &g_silt_children[index];
        if (child->process && child->constructing) {
            (void)sys_rpc(child->process, PROCESS_RPC_TERMINATE, 127, 0);
        }
    }
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        SiltChild* child = &g_silt_children[index];
        if (!child->process || !child->constructing) continue;
        NevaWaitResult waited;
        do {
            waited = sys_wait_capability(
                child->process, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
        } while (waited.status == NEVA_STATUS_INTERRUPTED);
        silt_child_remove(index);
    }
    if (g_silt_pipeline_group) (void)sys_handle_close(g_silt_pipeline_group);
    g_silt_pipeline_group = NEVA_INVALID_HANDLE;
    g_silt_pipeline_leader = 0;
}

void silt_children_clear_in_child(void) {
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        if (g_silt_children[index].process) {
            (void)sys_handle_close(g_silt_children[index].process);
        }
        if (g_silt_children[index].group) {
            (void)sys_handle_close(g_silt_children[index].group);
        }
        g_silt_children[index] = (SiltChild){ 0 };
    }
    if (g_silt_pipeline_group) (void)sys_handle_close(g_silt_pipeline_group);
    g_silt_pipeline_group = NEVA_INVALID_HANDLE;
    g_silt_pipeline_leader = 0;
    g_silt_pipeline_active = 0;
    g_silt_pipeline_foreground = 0;
    g_silt_job_enabled = 0;
}

int silt_pipeline_attach(uint32_t process, pid_t pid) {
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(process, PROCESS_RPC_SETPGID,
        g_silt_pipeline_group ? (uint64_t)g_silt_pipeline_leader : 0, 0);
    if (status != NEVA_STATUS_OK) return -1;
    if (!g_silt_pipeline_group) {
        int64_t group = (int64_t)sys_rpc(process, PROCESS_RPC_DUP_GROUP, 0, 0);
        if (group <= 0 || group > UINT32_MAX) return -1;
        g_silt_pipeline_group = (uint32_t)group;
        g_silt_pipeline_leader = pid;
    }
    return 0;
}

int silt_child_insert(pid_t pid, uint32_t process, int suspended) {
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        if (g_silt_children[index].pid != 0) continue;
        uint32_t retained_group = g_silt_pipeline_group
            ? sys_handle_dup(g_silt_pipeline_group,
                             HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                                 | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER)
            : 0;
        if (g_silt_pipeline_group && !retained_group) return -1;
        g_silt_children[index] = (SiltChild){
            .pid = pid,
            .process = process,
            .suspended = (uint8_t)suspended,
            .constructing = (uint8_t)suspended,
            .pgid = g_silt_pipeline_leader,
            .group = retained_group,
        };
        return 0;
    }
    return -1;
}

int silt_child_index(pid_t pid) {
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        if (g_silt_children[index].pid == pid) return index;
    }
    return -1;
}

void silt_child_remove(int index) {
    if (index < 0 || index >= SILT_CHILD_MAX) return;
    if (g_silt_children[index].process) {
        (void)sys_handle_close(g_silt_children[index].process);
    }
    if (g_silt_children[index].group) {
        (void)sys_handle_close(g_silt_children[index].group);
    }
    g_silt_children[index] = (SiltChild){ 0 };
}

static int wait_status(const NevaWaitResult* result) {
    if (result->kind == WAIT_KIND_STOPPED) {
        return ((result->exit_status & 0xff) << 8) | 0x7f;
    }
    if (result->kind == WAIT_KIND_CONTINUED) return 0xffff;
    if (result->termination_signal) return (int)result->termination_signal & 0x7f;
    return (result->exit_status & 0xff) << 8;
}

static pid_t wait_child(int index, int* status, int options) {
    uint32_t wait_options = WAIT_REPORT_EXITED;
    if (options & WUNTRACED) wait_options |= WAIT_REPORT_STOPPED;
    if (options & WCONTINUED) wait_options |= WAIT_REPORT_CONTINUED;
    if (options & WNOHANG) wait_options |= WAIT_NOHANG;
    NevaWaitResult result = sys_wait_capability(
        g_silt_children[index].process, wait_options,
        (options & WNOHANG) ? 0 : NEVA_DEADLINE_INFINITE);
    if (result.status == NEVA_STATUS_WOULD_BLOCK
        || result.status == NEVA_STATUS_TIMED_OUT) return 0;
    if (result.status != NEVA_STATUS_OK) {
        errno = result.status == NEVA_STATUS_NO_CHILD ? ECHILD
            : result.status == NEVA_STATUS_INTERRUPTED ? EINTR : EIO;
        return -1;
    }
    pid_t pid = (pid_t)result.child_pid;
    if (status) *status = wait_status(&result);
    if (result.kind == WAIT_KIND_EXITED) silt_child_remove(index);
    return pid;
}

pid_t waitpid(pid_t process, int* status, int options) {
    if ((options & ~(WNOHANG | WUNTRACED | WCONTINUED)) != 0 || process == 0
        || process < -1) {
        errno = EINVAL;
        return -1;
    }
    if (process > 0) {
        int index = silt_child_index(process);
        if (index < 0) {
            errno = ECHILD;
            return -1;
        }
        return wait_child(index, status, options);
    }
    int found = 0;
    for (int index = 0; index < SILT_CHILD_MAX; index++) {
        if (g_silt_children[index].pid == 0) continue;
        found = 1;
        pid_t result = wait_child(index, status, options | WNOHANG);
        if (result != 0) return result;
    }
    if (!found) {
        errno = ECHILD;
        return -1;
    }
    if (options & WNOHANG) return 0;
    // The zero selector is confined by Neva to the caller's direct children.
    // Blocking on one arbitrary child would hide another job's stop or exit.
    NevaWaitResult result = sys_wait_raw(0, WAIT_REPORT_EXITED
        | ((options & WUNTRACED) ? WAIT_REPORT_STOPPED : 0)
        | ((options & WCONTINUED) ? WAIT_REPORT_CONTINUED : 0),
        NEVA_DEADLINE_INFINITE);
    if (result.status != NEVA_STATUS_OK) {
        errno = result.status == NEVA_STATUS_INTERRUPTED ? EINTR : ECHILD;
        return -1;
    }
    if (status) *status = wait_status(&result);
    if (result.kind == WAIT_KIND_EXITED) {
        silt_child_remove(silt_child_index((pid_t)result.child_pid));
    }
    return (pid_t)result.child_pid;
}

pid_t wait(int* status) {
    return waitpid(-1, status, 0);
}

pid_t wait3(int* status, int options, struct rusage* usage) {
    if (usage) memset(usage, 0, sizeof(*usage));
    return waitpid(-1, status, options);
}
