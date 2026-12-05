#include "process_internal.h"

pid_t fork(void) {
    NevaForkResult result = sys_fork_capability_flags(
        NEVA_FORK_START_SUSPENDED);
    if (result.child_pid == 0) {
        silt_children_clear_in_child();
        return 0;
    }
    if (result.child_pid < 0 || !result.child_process_handle) {
        if (result.child_process_handle) {
            (void)sys_handle_close(result.child_process_handle);
        }
        errno = EAGAIN;
        return -1;
    }
    if ((g_silt_pipeline_active || g_silt_job_enabled)
        && silt_pipeline_attach(
               result.child_process_handle, (pid_t)result.child_pid) < 0) {
        (void)sys_rpc(
            result.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        NevaWaitResult waited = sys_wait_capability(
            result.child_process_handle, WAIT_REPORT_EXITED,
            NEVA_DEADLINE_INFINITE);
        (void)waited;
        (void)sys_handle_close(result.child_process_handle);
        errno = EAGAIN;
        return -1;
    }
    if (result.child_pid > INT32_MAX
        || silt_child_insert((pid_t)result.child_pid,
                             result.child_process_handle,
                             g_silt_pipeline_active || g_silt_job_enabled) < 0) {
        (void)sys_rpc(result.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        NevaWaitResult waited = sys_wait_capability(
            result.child_process_handle, WAIT_REPORT_EXITED,
            NEVA_DEADLINE_INFINITE);
        (void)waited;
        (void)sys_handle_close(result.child_process_handle);
        errno = EAGAIN;
        return -1;
    }
    silt_descriptors_after_fork_parent();
    if (!g_silt_pipeline_active && !g_silt_job_enabled
        && (NevaStatus)(int64_t)sys_rpc(
            result.child_process_handle, PROCESS_RPC_RESUME, 0, 0)
        != NEVA_STATUS_OK) {
        int index = silt_child_index((pid_t)result.child_pid);
        (void)sys_rpc(
            result.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        NevaWaitResult waited = sys_wait_capability(
            result.child_process_handle, WAIT_REPORT_EXITED,
            NEVA_DEADLINE_INFINITE);
        (void)waited;
        if (index >= 0) silt_child_remove(index);
        errno = EAGAIN;
        return -1;
    }
    return (pid_t)result.child_pid;
}

pid_t vfork(void) {
    // dash immediately execs or exits on this path. A regular COW fork keeps
    // the parent address space private while satisfying that contract.
    return fork();
}

static int build_argument_vector(char* const arguments[], char* bytes,
                                 size_t* byte_count, uint16_t* argument_count) {
    if (!arguments || !bytes || !byte_count || !argument_count) return -1;
    size_t cursor = 0;
    uint16_t count = 0;
    while (arguments[count]) {
        if (count == SILT_EXEC_ARGUMENT_MAX) return -1;
        size_t length = strlen(arguments[count]) + 1U;
        if (length > SILT_EXEC_BYTES_MAX - cursor) return -1;
        memcpy(bytes + cursor, arguments[count], length);
        cursor += length;
        count++;
    }
    if (count == 0) return -1;
    *byte_count = cursor;
    *argument_count = count;
    return 0;
}

int execve(const char* path, char* const arguments[], char* const environment[]) {
    if (!path || !arguments) {
        errno = EFAULT;
        return -1;
    }
    char bytes[SILT_EXEC_BYTES_MAX];
    size_t byte_count = 0;
    uint16_t argument_count = 0;
    if (build_argument_vector(
            arguments, bytes, &byte_count, &argument_count) < 0) {
        errno = E2BIG;
        return -1;
    }
    // Iterative rewriting bounds interpreter chains without recursive stack
    // growth. Every hop preserves argv[1..], including empty arguments.
    char rewritten[SILT_EXEC_BYTES_MAX];
    char current_path[NEVA_FS_PATH_MAX + 1U];
    if (strlen(path) >= sizeof(current_path)) { errno = ENAMETOOLONG; return -1; }
    strcpy(current_path, path);
    SiltCleanup executable_guard;
    uint32_t executable = 0;
    for (unsigned depth = 0; ; depth++) {
        char header[SILT_SHEBANG_BYTES] = { 0 };
        uint32_t mask = silt_cleanup_begin(&executable_guard);
        executable = silt_cleanup_adopt(
            &executable_guard, silt_resolve_executable(current_path, header));
        int saved_errno = errno;
        silt_cleanup_ready(mask);
        if (executable) break;
        silt_cleanup_end(&executable_guard);
        errno = saved_errno;
        if (errno != ENOEXEC || header[0] != '#' || header[1] != '!') return -1;
        if (depth == 4) { errno = ELOOP; return -1; }
        size_t end = 2;
        while (end < sizeof(header) && header[end] && header[end] != '\n') end++;
        if (end == sizeof(header) || header[end] != '\n') { errno = ENOEXEC; return -1; }
        while (end > 2 && (header[end - 1] == ' ' || header[end - 1] == '\t')) end--;
        header[end] = 0;
        char* interpreter = header + 2;
        while (*interpreter == ' ' || *interpreter == '\t') interpreter++;
        char* option = interpreter;
        while (*option && *option != ' ' && *option != '\t') option++;
        if (*option) *option++ = 0;
        while (*option == ' ' || *option == '\t') option++;
        if (*interpreter != '/') { errno = ENOEXEC; return -1; }
        char* next_arguments[SILT_EXEC_ARGUMENT_MAX + 1];
        unsigned next_count = 0;
        next_arguments[next_count++] = interpreter;
        if (*option) next_arguments[next_count++] = option;
        next_arguments[next_count++] = current_path;
        size_t cursor = strlen(bytes) + 1U;
        for (unsigned index = 1; index < argument_count; index++) {
            if (next_count == SILT_EXEC_ARGUMENT_MAX) { errno = E2BIG; return -1; }
            next_arguments[next_count++] = bytes + cursor;
            cursor += strlen(bytes + cursor) + 1U;
        }
        next_arguments[next_count] = NULL;
        char* next = rewritten;
        if (build_argument_vector(next_arguments, next, &byte_count, &argument_count) < 0) {
            errno = E2BIG; return -1;
        }
        strcpy(current_path, interpreter);
        memcpy(bytes, next, byte_count);
    }
    SiltExecInfoV3 info;
    memset(&info, 0, sizeof(info));
    info.magic = SILT_EXEC_INFO_MAGIC;
    info.version = SILT_EXEC_INFO_VERSION;
    info.total_size = sizeof(info);
    if (environment) {
        while (environment[info.environment_count]) {
            if (info.environment_count == SILT_EXEC_ENVIRONMENT_MAX) {
                silt_cleanup_end(&executable_guard);
                errno = E2BIG;
                return -1;
            }
            size_t length = strlen(environment[info.environment_count]);
            SiltExecStringV2* entry =
                &info.environment[info.environment_count];
            if (length > UINT16_MAX
                || silt_exec_string_append(
                       &info, environment[info.environment_count], length,
                       &entry->offset) < 0) {
                silt_cleanup_end(&executable_guard);
                errno = E2BIG;
                return -1;
            }
            entry->length = (uint16_t)length;
            info.environment_count++;
        }
    }
    if (silt_descriptors_exec_export(&info) < 0) {
        silt_cleanup_end(&executable_guard);
        errno = E2BIG;
        return -1;
    }
    int result = sys_exec_image(
        executable, bytes, byte_count, argument_count, &info, sizeof(info));
    silt_cleanup_end(&executable_guard);
    errno = result == NEVA_STATUS_ACCESS_DENIED ? EACCES
        : result == NEVA_STATUS_NOT_FOUND ? ENOENT : ENOEXEC;
    return -1;
}

int execvp(const char* file, char* const arguments[]) {
    if (!file || !*file) {
        errno = ENOENT;
        return -1;
    }
    if (strchr(file, '/')) return execve(file, arguments, environ);
    const char* path = getenv("PATH");
    if (!path || !*path) path = "/bin";
    size_t file_len = strlen(file);
    int saved_eacces = 0;
    const char* cursor = path;
    for (;;) {
        const char* colon = strchr(cursor, ':');
        size_t dir_len = colon ? (size_t)(colon - cursor) : strlen(cursor);
        char candidate[256];
        const char* dir = dir_len == 0 ? "." : cursor;
        size_t actual_dir_len = dir_len == 0 ? 1U : dir_len;
        int need_slash = actual_dir_len > 0 && dir[actual_dir_len - 1U] != '/';
        size_t total = actual_dir_len + (need_slash ? 1U : 0U) + file_len;
        if (total < sizeof(candidate)) {
            memcpy(candidate, dir, actual_dir_len);
            size_t pos = actual_dir_len;
            if (need_slash) candidate[pos++] = '/';
            memcpy(candidate + pos, file, file_len);
            candidate[pos + file_len] = '\0';
            execve(candidate, arguments, environ);
            if (errno == EACCES) saved_eacces = 1;
            else if (errno != ENOENT && errno != ENOTDIR) return -1;
        }
        if (!colon) break;
        cursor = colon + 1;
    }
    errno = saved_eacces ? EACCES : ENOENT;
    return -1;
}

int execlp(const char* file, const char* arg, ...) {
    char* argv[SILT_EXEC_ARGUMENT_MAX + 1];
    size_t count = 0;
    va_list args;
    va_start(args, arg);
    const char* current = arg;
    while (current && count < SILT_EXEC_ARGUMENT_MAX) {
        argv[count++] = (char*)(uintptr_t)current;
        current = va_arg(args, const char*);
    }
    va_end(args);
    if (current) {
        errno = E2BIG;
        return -1;
    }
    argv[count] = NULL;
    return execvp(file, argv);
}

int execv(const char* path, char* const argv[]) {
    return execve(path, argv, environ);
}

int execl(const char* path, const char* arg, ...) {
    char* argv[SILT_EXEC_ARGUMENT_MAX + 1];
    size_t count = 0;
    va_list args;
    va_start(args, arg);
    const char* current = arg;
    while (current && count < SILT_EXEC_ARGUMENT_MAX) {
        argv[count++] = (char*)(uintptr_t)current;
        current = va_arg(args, const char*);
    }
    va_end(args);
    if (current) {
        errno = E2BIG;
        return -1;
    }
    argv[count] = NULL;
    return execv(path, argv);
}
