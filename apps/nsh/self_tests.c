#include "nsh_internal.h"

int nsh_test_tty_authority(uint32_t tty, uint32_t group) {
    NevaProcessGroupInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return -1;
    }
    if (sys_service_call(tty, PTY_SLAVE_RPC_SET_FOREGROUND,
            0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_ACCESS_DENIED) {
        return -1;
    }
    uint32_t no_signal = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER);
    NevaServiceResult denied = no_signal ? sys_service_call(
        nsh_catalog(), SESSION_CONTROL_RPC_SET_FOREGROUND,
        info.generation, info.session_id, no_signal, 0,
        NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    if (no_signal) (void)sys_handle_close(no_signal);

    uint32_t stale_group = sys_handle_dup(
        group, HANDLE_RIGHT_RPC | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_INSPECT
                   | HANDLE_RIGHT_TRANSFER);
    NevaServiceResult stale = stale_group ? sys_service_call(
        nsh_catalog(), SESSION_CONTROL_RPC_SET_FOREGROUND,
        info.generation + 1U, info.session_id, stale_group, 0,
        NEVA_DEADLINE_INFINITE)
        : (NevaServiceResult){ .status = NEVA_STATUS_BAD_HANDLE };
    if (stale_group) (void)sys_handle_close(stale_group);
    return denied.status != NEVA_STATUS_OK
            && stale.status == NEVA_STATUS_STALE ? 0 : -1;
}

int nsh_test_vmo_contract(void) {
    int64_t result = sys_vmo_create_anonymous(
        2 * USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
        VM_OBJECT_FLAG_RESIZABLE);
    if (result <= 0 || result > UINT32_MAX) return -1;
    uint32_t vmo = (uint32_t)result;
    NevaVmObjectInfoV1 info = { 0 };
    int valid = (NevaStatus)(int64_t)sys_rpc(
            vmo, VM_OBJECT_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            sizeof(info)) == NEVA_STATUS_OK
        && info.magic == NEVA_VM_OBJECT_INFO_MAGIC
        && info.version == NEVA_PAGER_ABI_VERSION
        && info.size == sizeof(info)
        && info.flags
               == (VM_OBJECT_FLAG_ANONYMOUS | VM_OBJECT_FLAG_RESIZABLE)
        && info.max_prot == (VM_PROT_READ | VM_PROT_WRITE)
        && info.object_id != 0 && info.generation == 1
        && info.size_bytes == 2 * USER_PAGE_SIZE
        && info.resident_pages == 0 && info.pager_id == 0
        && sys_mmap_raw(NULL, USER_PAGE_SIZE, VM_PROT_READ,
                        VM_MAP_SHARED | VM_MAP_INHERIT, vmo, 0)
               == NEVA_STATUS_NOT_SUPPORTED
        && sys_vmo_create_anonymous(
               USER_PAGE_SIZE - 1, VM_PROT_READ, 0)
               == NEVA_STATUS_INVALID_ARGUMENT
        && sys_vmo_create_anonymous(
               USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC, 0)
               == NEVA_STATUS_ACCESS_DENIED;
    int close_status = sys_handle_close(vmo);
    return valid && close_status == 0 ? 0 : -1;
}

int nsh_check_user_catalog(void) {
    NevaStartupHandleV1 catalog_record;
    NevaStartupHandleV1 forbidden;
    NevaStatus catalog_status = neva_startup_find("catalog", &catalog_record);
    if (neva_geteuid() != 1000 || catalog_status != NEVA_STATUS_OK
        || catalog_record.object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || neva_startup_find("factory", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("auth", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("autologin", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("session.exec", &forbidden)
               != NEVA_STATUS_NOT_FOUND) {
        neva_println("B8_USER_CATALOG: startup authority mismatch");
        return -1;
    }
    NevaServiceResult count = sys_service_call(
        catalog_record.handle, NAMED_RPC_COUNT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    NevaServiceResult own_result = sys_service_call(
        catalog_record.handle, NAMED_RPC_LOOKUP, 1000, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    NevaServiceResult foreign_result = sys_service_call(
        catalog_record.handle, NAMED_RPC_LOOKUP, 1001, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    NevaServiceResult system_result = sys_service_call(
        catalog_record.handle, NAMED_RPC_LOOKUP, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (own_result.handle) (void)sys_handle_close(own_result.handle);
    int valid = count.status == 1 && own_result.status == NEVA_STATUS_OK
        && own_result.handle != 0
        && foreign_result.status == NEVA_STATUS_ACCESS_DENIED
        && system_result.status == NEVA_STATUS_ACCESS_DENIED;
    if (!valid) {
        neva_print("B8_USER_CATALOG: results count=");
        neva_print_int((uint64_t)(int64_t)count.status);
        neva_print(" own=");
        neva_print_int((uint64_t)(int64_t)own_result.status);
        neva_print(" handle=");
        neva_print_int(own_result.handle);
        neva_print(" foreign=");
        neva_print_int((uint64_t)(int64_t)foreign_result.status);
        neva_print(" system=");
        neva_print_int((uint64_t)(int64_t)system_result.status);
        neva_putc('\n');
    }
    return valid ? 0 : -1;
}

int nsh_check_session_manager(void) {
    int process_group = getpgrp();
    int session = getsid(0);
    return process_group > 0 && getpgid(0) == process_group && session > 0
        && setpgid(0, process_group) == NEVA_STATUS_OK
        && setsid() == NEVA_STATUS_ACCESS_DENIED
        && killpg(process_group, SIGCONT) == NEVA_STATUS_OK ? 0 : -1;
}

int nsh_test_fork_exec(void) {
    NevaStartupHandleV1 self_record;
    NevaStartupHandleV1 executable_record;
    NevaProcessJobInfoV1 self_info;
    NevaProcessJobInfoV1 child_before;
    NevaProcessJobInfoV1 child_after = { 0 };
    if (neva_startup_find("process", &self_record) != NEVA_STATUS_OK) return -1;
    if (neva_startup_find("self.exec", &executable_record) != NEVA_STATUS_OK) {
        return -1;
    }
    if (executable_record.object_type != NEVA_OBJECT_TYPE_FILE) return -1;
    if ((NevaStatus)(int64_t)sys_rpc(
            self_record.handle, PROCESS_RPC_QUERY_JOB_CONTROL,
            (uint64_t)(uintptr_t)&self_info, sizeof(self_info))
            != NEVA_STATUS_OK) return -1;
    NevaForkResult fork_result = sys_fork_capability();
    if (fork_result.child_pid == 0) {
        static const char arguments[] = "shell c7-exec-probe";
        sys_exec_handle(
            executable_record.handle, arguments, sizeof(arguments) - 1U);
        sys_exit(127);
    }
    if (fork_result.child_pid < 0 || !fork_result.child_process_handle) {
        return -1;
    }
    NevaStatus before_query = (NevaStatus)(int64_t)sys_rpc(
        fork_result.child_process_handle, PROCESS_RPC_QUERY_JOB_CONTROL,
        (uint64_t)(uintptr_t)&child_before, sizeof(child_before));
    int inherited = before_query == NEVA_STATUS_OK
        && child_before.job_control_id == self_info.job_control_id
        && child_before.session_id == self_info.session_id
        && child_before.process_group_id == self_info.process_group_id
        && child_before.process_group_generation
               == self_info.process_group_generation;
    NevaWaitResult waited = sys_wait_capability(
        fork_result.child_process_handle, WAIT_REPORT_EXITED,
        NEVA_DEADLINE_INFINITE);
    int preserved = inherited && waited.status == NEVA_STATUS_OK
        && waited.exit_status == 0
        && (NevaStatus)(int64_t)sys_rpc(
               fork_result.child_process_handle,
               PROCESS_RPC_QUERY_JOB_CONTROL,
               (uint64_t)(uintptr_t)&child_after, sizeof(child_after))
               == NEVA_STATUS_OK
        && child_after.state == NEVA_PROCESS_EXITED
        && child_after.job_control_id == child_before.job_control_id
        && child_after.session_id == child_before.session_id
        && child_after.process_group_id == child_before.process_group_id
        && child_after.process_group_generation
               == child_before.process_group_generation;
    if (!preserved) {
        if (before_query != NEVA_STATUS_OK) {
            memset(&child_before, 0, sizeof(child_before));
        }
        neva_print("C7_FORK_EXEC_DETAIL: wait=");
        neva_print_int((uint64_t)(int64_t)waited.status);
        neva_print(" exit=");
        neva_print_int((uint64_t)(int64_t)waited.exit_status);
        neva_print(" query="); neva_print_int((uint64_t)(int64_t)before_query);
        neva_print(" inherited="); neva_print_int(inherited);
        neva_print(" state="); neva_print_int(child_after.state);
        neva_print(" job="); neva_print_int(self_info.job_control_id);
        neva_putc('/'); neva_print_int(child_before.job_control_id);
        neva_putc('/'); neva_print_int(child_after.job_control_id);
        neva_print(" sid="); neva_print_int(self_info.session_id);
        neva_putc('/'); neva_print_int(child_before.session_id);
        neva_putc('/'); neva_print_int(child_after.session_id);
        neva_print(" pgid="); neva_print_int(self_info.process_group_id);
        neva_putc('/'); neva_print_int(child_before.process_group_id);
        neva_putc('/'); neva_print_int(child_after.process_group_id);
        neva_println("");
    }
    (void)sys_handle_close(fork_result.child_process_handle);
    return preserved ? 0 : -1;
}
