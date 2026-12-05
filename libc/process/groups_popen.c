#include "process_internal.h"

int kill(pid_t process, int signal_number) {
    if (process <= 0 && process != -1 && process != INT32_MIN) {
        return killpg(-process, signal_number);
    }
    if (signal_number < 0 || signal_number >= NSIG || process <= 0) {
        errno = process <= 0 ? ENOSYS : EINVAL;
        return -1;
    }
    if (process == getpid()) {
        NevaStartupHandleV1 record;
        if (neva_startup_find("process", &record) != NEVA_STATUS_OK) {
            errno = ESRCH;
            return -1;
        }
        NevaStatus result = (NevaStatus)(int64_t)sys_rpc(
            record.handle, PROCESS_RPC_SIGNAL, (uint64_t)signal_number, 0);
        if (result != NEVA_STATUS_OK) {
            errno = result == NEVA_STATUS_INVALID_ARGUMENT ? EINVAL : ESRCH;
            return -1;
        }
        return 0;
    }
    int index = silt_child_index(process);
    if (index < 0) {
        int result = sys_kill((uint32_t)process, signal_number);
        if (result == 0) return 0;
        errno = result == NEVA_STATUS_ACCESS_DENIED ? EPERM
            : result == NEVA_STATUS_INVALID_ARGUMENT ? EINVAL : ESRCH;
        return -1;
    }
    NevaStatus result = (NevaStatus)(int64_t)sys_rpc(
        g_silt_children[index].process, PROCESS_RPC_SIGNAL,
        (uint64_t)signal_number, 0);
    if (result != NEVA_STATUS_OK) {
        errno = result == NEVA_STATUS_INVALID_ARGUMENT ? EINVAL : ESRCH;
        return -1;
    }
    return 0;
}

pid_t getppid(void) {
    NevaStartupHandleV1 record;
    NevaProcessInfoV1 info;
    if (neva_startup_find("process", &record) != NEVA_STATUS_OK
        || (NevaStatus)(int64_t)sys_rpc(
               record.handle, PROCESS_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return 0;
    }
    return (pid_t)info.parent_process_id;
}

static uint32_t posix_process_handle(pid_t process) {
    if (process == 0 || process == getpid()) {
        NevaStartupHandleV1 record;
        return neva_startup_find("process", &record) == NEVA_STATUS_OK
            ? record.handle : 0;
    }
    int index = silt_child_index(process);
    return index >= 0 ? g_silt_children[index].process : 0;
}

// Only called while the guarded wrapper has blocked signal delivery. Query
// actual membership: a child may have changed group/session since fork.
static uint32_t silt_group_acquire(int process_group) {
    uint32_t process = posix_process_handle(0);
    if (process_group
        && (int64_t)sys_rpc(process, PROCESS_RPC_GETPGID, 0, 0) != process_group) {
        process = 0;
        for (int index = 0; index < SILT_CHILD_MAX; index++) {
            uint32_t child = g_silt_children[index].process;
            if (child && (int64_t)sys_rpc(child, PROCESS_RPC_GETPGID, 0, 0) == process_group) {
                process = child;
                break;
            }
        }
    }
    uint32_t selector = process ? 0 : (uint32_t)process_group;
    if (!process) process = posix_process_handle(0);
    int64_t group = process ? (int64_t)sys_rpc(process, PROCESS_RPC_DUP_GROUP, selector, 0) : 0;
    return group > 0 && group <= UINT32_MAX ? (uint32_t)group : 0;
}

uint32_t silt_group_acquire_guarded(SiltCleanup* cleanup, int process_group) {
    uint32_t mask = silt_cleanup_begin(cleanup);
    (void)silt_cleanup_adopt(cleanup, silt_group_acquire(process_group));
    silt_cleanup_ready(mask);
    return cleanup->handle;
}

static int process_group_error(int64_t status) {
    errno = status == NEVA_STATUS_ACCESS_DENIED ? EPERM
        : status == NEVA_STATUS_BUSY ? EACCES
        : status == NEVA_STATUS_INVALID_ARGUMENT ? EINVAL
        : status == NEVA_STATUS_NO_MEMORY || status == NEVA_STATUS_LIMIT_REACHED ? EAGAIN
        : ESRCH;
    return -1;
}

pid_t getpgid(pid_t process) {
    uint32_t handle = process >= 0 ? posix_process_handle(process) : 0;
    uint32_t selector = handle ? 0 : (uint32_t)process;
    if (!handle && process > 0) handle = posix_process_handle(0);
    if (!handle) { errno = ESRCH; return -1; }
    int64_t result = (int64_t)sys_rpc(handle, PROCESS_RPC_GETPGID, selector, 0);
    return result > 0 ? (pid_t)result : process_group_error(result);
}

pid_t getsid(pid_t process) {
    uint32_t handle = process >= 0 ? posix_process_handle(process) : 0;
    uint32_t selector = handle ? 0 : (uint32_t)process;
    if (!handle && process > 0) handle = posix_process_handle(0);
    if (!handle) { errno = ESRCH; return -1; }
    int64_t result = (int64_t)sys_rpc(handle, PROCESS_RPC_GETSID, selector, 0);
    return result > 0 ? (pid_t)result : process_group_error(result);
}

pid_t setsid(void) {
    uint32_t handle = posix_process_handle(0);
    if (!handle) { errno = ESRCH; return -1; }
    int64_t result = (int64_t)sys_rpc(handle, PROCESS_RPC_SETSID, 0, 0);
    return result > 0 ? (pid_t)result : process_group_error(result);
}

pid_t getpgrp(void) { return getpgid(0); }

int setpgid(pid_t process, pid_t group) {
    if (process < 0 || group < 0) { errno = EINVAL; return -1; }
    uint32_t handle = posix_process_handle(process);
    if (!handle) { errno = ESRCH; return -1; }
    int64_t result = (int64_t)sys_rpc(handle, PROCESS_RPC_SETPGID, (uint64_t)group, 0);
    return result == NEVA_STATUS_OK ? 0 : process_group_error(result);
}

int killpg(pid_t process_group, int signal_number) {
    if (process_group < 0 || signal_number < 0 || signal_number >= NSIG) {
        errno = EINVAL; return -1;
    }
    SiltCleanup cleanup;
    uint32_t group = silt_group_acquire_guarded(&cleanup, process_group);
    if (!group) { silt_cleanup_end(&cleanup); errno = ESRCH; return -1; }
    NevaProcessGroupInfoV1 info;
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(group, PROCESS_GROUP_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, sizeof(info));
    if (status == NEVA_STATUS_OK) status = (NevaStatus)(int64_t)sys_rpc(group,
        PROCESS_GROUP_RPC_SIGNAL, (uint64_t)signal_number, info.generation);
    silt_cleanup_end(&cleanup);
    if (status == NEVA_STATUS_OK) return 0;
    errno = ESRCH;
    return -1;
}

int system(const char* command) {
    if (!command) return 1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", command, (char*)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}

typedef struct SiltPopenEntry {
    FILE* stream;
    pid_t pid;
} SiltPopenEntry;

static SiltPopenEntry g_popen_table[8];

FILE* popen(const char* command, const char* type) {
    if (!command || !type || (type[0] != 'r' && type[0] != 'w') || type[1] != '\0') {
        errno = EINVAL;
        return NULL;
    }
    int slot = -1;
    for (int i = 0; i < 8; i++) {
        if (!g_popen_table[i].stream) { slot = i; break; }
    }
    if (slot < 0) { errno = EMFILE; return NULL; }
    int fds[2];
    if (pipe(fds) < 0) return NULL;
    int is_read = (type[0] == 'r');
    pid_t pid = fork();
    if (pid < 0) {
        int saved = errno;
        close(fds[0]);
        close(fds[1]);
        errno = saved;
        return NULL;
    }
    if (pid == 0) {
        if (is_read) {
            close(fds[0]);
            if (fds[1] != 1) { dup2(fds[1], 1); close(fds[1]); }
        } else {
            close(fds[1]);
            if (fds[0] != 0) { dup2(fds[0], 0); close(fds[0]); }
        }
        execl("/bin/sh", "sh", "-c", command, (char*)NULL);
        _exit(127);
    }
    int parent_fd = is_read ? fds[0] : fds[1];
    close(is_read ? fds[1] : fds[0]);
    FILE* stream = fdopen(parent_fd, type);
    if (!stream) {
        int saved = errno;
        close(parent_fd);
        (void)waitpid(pid, NULL, 0);
        errno = saved;
        return NULL;
    }
    g_popen_table[slot] = (SiltPopenEntry){ .stream = stream, .pid = pid };
    return stream;
}

int pclose(FILE* stream) {
    if (!stream) { errno = EINVAL; return -1; }
    pid_t pid = -1;
    for (int i = 0; i < 8; i++) {
        if (g_popen_table[i].stream == stream) {
            pid = g_popen_table[i].pid;
            g_popen_table[i].stream = NULL;
            g_popen_table[i].pid = 0;
            break;
        }
    }
    fclose(stream);
    if (pid <= 0) { errno = ECHILD; return -1; }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}
