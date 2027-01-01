#include "silt_sys_internal.h"

#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef WNOHANG
#define WNOHANG 1
#endif
#ifndef WUNTRACED
#define WUNTRACED 2
#endif
#ifndef WCONTINUED
#define WCONTINUED 8
#endif

#define SILT_CHILD_MAX 64U

typedef struct {
    int in_use;
    pid_t pid;
    uint32_t handle;
    uint32_t group;
    pid_t pgid;
    uint8_t suspended;
    uint8_t constructing;
    uint8_t wait_cached;
    NevaWaitResult cached_res;
} SiltSysChild;

static SiltSysChild g_children[SILT_CHILD_MAX];
#if defined(__mips__)
// MIPS32 user_mips32.ld has no PT_TLS segment; avoid emitting STT_TLS symbols.
static uint64_t t_user_sigmask;
static int t_in_sigcancel;
#else
static _Thread_local uint64_t t_user_sigmask;
static _Thread_local int t_in_sigcancel;
#endif
static uint32_t g_pipeline_group;
static pid_t g_pipeline_leader;
static int g_pipeline_active;
static int g_pipeline_foreground;
static int g_job_enabled;
static int g_job_foreground;
static uint32_t g_self_proc_handle;
static volatile uint32_t g_self_pgroup_handle;
static volatile uint32_t g_cached_ldso_vmo;
static void (*g_user_handlers[64])(int);
static unsigned long g_user_sigflags[64];

static int child_insert(pid_t pid, uint32_t handle, int suspended) {
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (!g_children[i].in_use) {
            uint32_t retained_group = g_pipeline_group
                ? sys_handle_dup(g_pipeline_group,
                                 HANDLE_RIGHT_RPC | HANDLE_RIGHT_INSPECT
                                     | HANDLE_RIGHT_SIGNAL | HANDLE_RIGHT_TRANSFER)
                : 0;
            if (g_pipeline_group && !retained_group) return -1;
            g_children[i] = (SiltSysChild){
                .in_use = 1,
                .pid = pid,
                .handle = handle,
                .group = retained_group,
                .pgid = g_pipeline_leader,
                .suspended = (uint8_t)suspended,
                .constructing = (uint8_t)suspended,
            };
            return 0;
        }
    }
    return -1;
}

static int child_find(pid_t pid) {
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (g_children[i].in_use && g_children[i].pid == pid) return (int)i;
    }
    return -1;
}

static void child_remove(int idx) {
    if (idx < 0 || (uint32_t)idx >= SILT_CHILD_MAX) return;
    if (g_children[idx].handle) (void)sys_handle_close(g_children[idx].handle);
    if (g_children[idx].group) (void)sys_handle_close(g_children[idx].group);
    g_children[idx] = (SiltSysChild){ 0 };
}

static SiltSysLock g_proc_lock;

#define SILT_THREAD_NAME_MAX 32U
typedef struct {
    uint32_t tid;
    char name[16];
} SiltThreadName;
static SiltThreadName g_thread_names[SILT_THREAD_NAME_MAX];

void silt_sys_children_clear_in_child(void) {
    silt_sys_lock_reset(&g_proc_lock);
    silt_sys_lock_reset(&g_silt_fd_lock);
    silt_sys_event_reset_locks_in_child();
    silt_sys_mem_reset_locks_in_child();
    silt_sys_procfs_reset_locks_in_child();
    silt_sys_fd_after_fork_child();
    memset(g_thread_names, 0, sizeof(g_thread_names));
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (g_children[i].in_use) {
            if (g_children[i].handle) (void)sys_handle_close(g_children[i].handle);
            if (g_children[i].group) (void)sys_handle_close(g_children[i].group);
        }
        g_children[i] = (SiltSysChild){ 0 };
    }
    if (g_pipeline_group) (void)sys_handle_close(g_pipeline_group);
    g_pipeline_group = NEVA_INVALID_HANDLE;
    g_pipeline_leader = 0;
    g_pipeline_active = 0;
    g_pipeline_foreground = 0;
    g_job_enabled = 0;
    silt_sys_own_group_invalidate();
}

static int pipeline_attach(uint32_t process, pid_t pid) {
    NevaStatus status = (NevaStatus)(int64_t)sys_rpc(
        process, PROCESS_RPC_SETPGID,
        g_pipeline_group ? (uint64_t)g_pipeline_leader : 0, 0);
    if (status != NEVA_STATUS_OK) return -1;
    if (!g_pipeline_group) {
        int64_t group = (int64_t)sys_rpc(process, PROCESS_RPC_DUP_GROUP, 0, 0);
        if (group <= 0 || group > UINT32_MAX) return -1;
        g_pipeline_group = (uint32_t)group;
        g_pipeline_leader = pid;
    }
    return 0;
}

__attribute__((visibility("default")))
void silt_pipeline_abort(void) {
    g_pipeline_active = 0;
    g_pipeline_foreground = 0;
    g_job_enabled = 0;
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        SiltSysChild* child = &g_children[i];
        if (child->in_use && child->handle && child->constructing) {
            (void)sys_rpc(child->handle, PROCESS_RPC_TERMINATE, 127, 0);
        }
    }
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        SiltSysChild* child = &g_children[i];
        if (!child->in_use || !child->handle || !child->constructing) continue;
        NevaWaitResult waited;
        do {
            waited = sys_wait_capability(
                child->handle, WAIT_REPORT_EXITED, NEVA_DEADLINE_INFINITE);
        } while (waited.status == NEVA_STATUS_INTERRUPTED);
        child_remove((int)i);
    }
    if (g_pipeline_group) (void)sys_handle_close(g_pipeline_group);
    g_pipeline_group = NEVA_INVALID_HANDLE;
    g_pipeline_leader = 0;
}

__attribute__((visibility("default")))
void silt_pipeline_begin(void) {
    if (g_pipeline_active || g_pipeline_group) silt_pipeline_abort();
    g_pipeline_active = 1;
    g_pipeline_foreground = 0;
}

__attribute__((visibility("default")))
int silt_pipeline_end(void) {
    if (g_pipeline_foreground && g_pipeline_group
        && silt_sys_controlling_set_foreground(g_pipeline_group) != NEVA_STATUS_OK) {
        silt_pipeline_abort();
        errno = EIO;
        return -1;
    }
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        SiltSysChild* child = &g_children[i];
        if (!child->in_use || !child->handle || !child->constructing || !child->suspended) {
            continue;
        }
        if ((NevaStatus)(int64_t)sys_rpc(child->handle, PROCESS_RPC_RESUME, 0, 0)
            != NEVA_STATUS_OK) {
            silt_pipeline_abort();
            errno = EAGAIN;
            return -1;
        }
        child->suspended = 0;
    }
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        g_children[i].constructing = 0;
    }
    g_pipeline_foreground = 0;
    g_pipeline_active = 0;
    if (g_pipeline_group) (void)sys_handle_close(g_pipeline_group);
    g_pipeline_group = NEVA_INVALID_HANDLE;
    g_pipeline_leader = 0;
    return 0;
}

__attribute__((visibility("default")))
void silt_job_prepare(int group, int foreground) {
    g_job_enabled = group >= 0;
    g_job_foreground = foreground;
}

__attribute__((visibility("default")))
int silt_job_finish(int pid) {
    int idx = child_find((pid_t)pid);
    if (idx < 0) { errno = ECHILD; return -1; }
    if (g_job_enabled && g_job_foreground && g_children[idx].group) {
        if (g_pipeline_active) {
            g_pipeline_foreground = 1;
        } else if (silt_sys_controlling_set_foreground(g_children[idx].group)
                   != NEVA_STATUS_OK) {
            silt_pipeline_abort();
            errno = EIO;
            return -1;
        }
    }
    int result = g_pipeline_active ? 0 : silt_pipeline_end();
    g_job_enabled = 0;
    return result;
}

long silt_sys_clone(unsigned long flags, void* stack, int* ptid, void* tls,
                    int* ctid) {
    (void)stack; (void)ptid; (void)tls; (void)ctid;
    if ((flags & CLONE_THREAD) != 0) return -ENOSYS;

    int job_suspend = g_pipeline_active || g_job_enabled;
    int need_suspend = job_suspend
        || (__atomic_load_n(&g_silt_open_tcp_sockets, __ATOMIC_RELAXED) != 0U)
        || (g_user_handlers[SIGCHLD] != NULL)
        || silt_sys_is_multithreaded();
    NevaForkResult res = sys_fork_capability_flags(
        need_suspend ? NEVA_FORK_START_SUSPENDED : 0U);
    if (res.child_pid == 0) {
        silt_sys_children_clear_in_child();
        return 0;
    }
    if (res.child_pid < 0 || !res.child_process_handle) {
        if (res.child_process_handle) (void)sys_handle_close(res.child_process_handle);
        return -EAGAIN;
    }
    if (job_suspend
        && pipeline_attach(res.child_process_handle, (pid_t)res.child_pid) < 0) {
        (void)sys_rpc(res.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        (void)sys_wait_capability(res.child_process_handle, WAIT_REPORT_EXITED,
                                  NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(res.child_process_handle);
        return -EAGAIN;
    }
    silt_sys_lock(&g_proc_lock);
    int inserted = (res.child_pid <= INT32_MAX)
        ? child_insert((pid_t)res.child_pid, res.child_process_handle, job_suspend)
        : -1;
    silt_sys_unlock(&g_proc_lock);
    if (inserted < 0) {
        (void)sys_rpc(res.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        (void)sys_wait_capability(res.child_process_handle, WAIT_REPORT_EXITED,
                                  NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(res.child_process_handle);
        return -EAGAIN;
    }
    if (need_suspend) {
        silt_sys_fd_after_fork_parent();
        if (!job_suspend
            && (NevaStatus)(int64_t)sys_rpc(
                res.child_process_handle, PROCESS_RPC_RESUME, 0, 0) != NEVA_STATUS_OK) {
            (void)sys_rpc(res.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
            (void)sys_wait_capability(res.child_process_handle, WAIT_REPORT_EXITED,
                                      NEVA_DEADLINE_INFINITE);
            silt_sys_lock(&g_proc_lock);
            int idx = child_find((pid_t)res.child_pid);
            if (idx >= 0) child_remove(idx);
            silt_sys_unlock(&g_proc_lock);
            return -EAGAIN;
        }
    }
    return (long)res.child_pid;
}

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} SiltElf64Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} SiltElf64Phdr;

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} SiltElf32Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} SiltElf32Phdr;

static int elf_find_interp_from_buf(const uint8_t* page0, size_t len,
                                    char* out, size_t cap) {
    if (!page0 || len < 6U || !out || cap < 2U) return -1;
    if (page0[0] != 0x7FU || page0[1] != 'E'
        || page0[2] != 'L' || page0[3] != 'F'
        || page0[5] != 1U) {
        return -1;
    }
    if (page0[4] == 2U) {
        if (len < sizeof(SiltElf64Ehdr)) return -2;
        SiltElf64Ehdr hdr;
        memcpy(&hdr, page0, sizeof(hdr));
        if (hdr.e_phentsize != sizeof(SiltElf64Phdr)
            || hdr.e_phnum == 0 || hdr.e_phnum > 64U
            || hdr.e_phoff > USER_PAGE_SIZE
            || (uint64_t)hdr.e_phnum * sizeof(SiltElf64Phdr)
                   > USER_PAGE_SIZE - hdr.e_phoff) {
            return -1;
        }
        if (hdr.e_phoff > len
            || (uint64_t)hdr.e_phnum * sizeof(SiltElf64Phdr) > len - hdr.e_phoff) {
            return -2;
        }
        for (uint16_t i = 0; i < hdr.e_phnum; i++) {
            SiltElf64Phdr ph;
            memcpy(&ph, page0 + hdr.e_phoff + (uint64_t)i * sizeof(ph), sizeof(ph));
            if (ph.p_type == 3U /* PT_INTERP */) {
                if (ph.p_filesz == 0 || ph.p_filesz > cap
                    || ph.p_offset > USER_PAGE_SIZE
                    || ph.p_filesz > USER_PAGE_SIZE - ph.p_offset) {
                    return -1;
                }
                if (ph.p_offset > len || ph.p_filesz > len - ph.p_offset) {
                    return -2;
                }
                memcpy(out, page0 + ph.p_offset, (size_t)ph.p_filesz);
                out[ph.p_filesz - 1U] = '\0';
                return 1;
            }
        }
        return 0;
    }
    if (page0[4] == 1U) {
        if (len < sizeof(SiltElf32Ehdr)) return -2;
        SiltElf32Ehdr hdr32;
        memcpy(&hdr32, page0, sizeof(hdr32));
        if (hdr32.e_phentsize != sizeof(SiltElf32Phdr)
            || hdr32.e_phnum == 0 || hdr32.e_phnum > 64U
            || hdr32.e_phoff > USER_PAGE_SIZE
            || (uint64_t)hdr32.e_phnum * sizeof(SiltElf32Phdr)
                   > USER_PAGE_SIZE - hdr32.e_phoff) {
            return -1;
        }
        if (hdr32.e_phoff > len
            || (uint64_t)hdr32.e_phnum * sizeof(SiltElf32Phdr) > len - hdr32.e_phoff) {
            return -2;
        }
        for (uint16_t i = 0; i < hdr32.e_phnum; i++) {
            SiltElf32Phdr ph32;
            memcpy(&ph32, page0 + hdr32.e_phoff + (size_t)i * sizeof(ph32),
                   sizeof(ph32));
            if (ph32.p_type == 3U /* PT_INTERP */) {
                if (ph32.p_filesz == 0 || ph32.p_filesz > cap
                    || ph32.p_offset > USER_PAGE_SIZE
                    || ph32.p_filesz > USER_PAGE_SIZE - ph32.p_offset) {
                    return -1;
                }
                if (ph32.p_offset > len || ph32.p_filesz > len - ph32.p_offset) {
                    return -2;
                }
                memcpy(out, page0 + ph32.p_offset, (size_t)ph32.p_filesz);
                out[ph32.p_filesz - 1U] = '\0';
                return 1;
            }
        }
        return 0;
    }
    return -1;
}

static int elf_find_interp(uint32_t vmo, char* out, size_t cap) {
    if (!vmo || !out || cap < 2U) return -1;
    int64_t page0_raw = sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ, VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        vmo, 0);
    if (page0_raw < (int64_t)USER_MMAP_BASE) return -1;
    int rc = elf_find_interp_from_buf(
        (const uint8_t*)(uintptr_t)page0_raw, USER_PAGE_SIZE, out, cap);
    (void)sys_munmap((void*)(uintptr_t)page0_raw, USER_PAGE_SIZE);
    return rc < 0 ? -1 : rc;
}

static uint32_t resolve_exec_vmo(const char* path, uint8_t* head_out,
                                 size_t head_cap, size_t* head_len_out,
                                 int* err_out) {
    if (head_len_out) *head_len_out = 0;
    char norm[NEVA_FS_PATH_MAX + 1U];
    int nrc = silt_sys_normalize_path(path, norm);
    if (nrc < 0) {
        if (err_out) *err_out = nrc;
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult file = silt_sys_resolve_path(
        norm, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ);
    if (file.status != NEVA_STATUS_OK || !file.handle) {
        if (err_out) *err_out = -silt_sys_status_errno(file.status);
        return NEVA_INVALID_HANDLE;
    }

    NevaRemoteFileInfoV1 finfo = { 0 };
    int qrc = silt_sys_query_file(file.handle, &finfo);
    if (qrc < 0 || !(finfo.rights & HANDLE_RIGHT_EXECUTE_MAP)
        || (finfo.mode & 0111U) == 0) {
        (void)sys_handle_close(file.handle);
        if (err_out) *err_out = -EACCES;
        return NEVA_INVALID_HANDLE;
    }
    if (head_out && head_cap > 0U) {
        size_t want = finfo.byte_size < head_cap
            ? (size_t)finfo.byte_size : head_cap;
        if (want == 0) {
            (void)sys_handle_close(file.handle);
            if (err_out) *err_out = -ENOEXEC;
            return NEVA_INVALID_HANDLE;
        }
        memset(head_out, 0, want < 128U ? 128U : 0U);
        int got = silt_sys_file_read_head(
            file.handle, finfo.change_generation, head_out, (uint32_t)want);
        if (got < 0) {
            (void)sys_handle_close(file.handle);
            if (err_out) *err_out = got;
            return NEVA_INVALID_HANDLE;
        }
        if (head_len_out) *head_len_out = (size_t)got;
        if (got < 4 || memcmp(head_out, "\177ELF", 4) != 0) {
            (void)sys_handle_close(file.handle);
            if (err_out) *err_out = -ENOEXEC;
            return NEVA_INVALID_HANDLE;
        }
    }

    NevaServiceResult pager = silt_sys_service_call(
        file.handle, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(file.handle);
    if (pager.status != NEVA_STATUS_OK || !pager.handle) {
        if (err_out) *err_out = -silt_sys_status_errno(pager.status);
        return NEVA_INVALID_HANDLE;
    }

    NevaServiceResult vmo = silt_sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(pager.handle);
    if (vmo.status != NEVA_STATUS_OK || !vmo.handle) {
        if (err_out) *err_out = -silt_sys_status_errno(vmo.status);
        return NEVA_INVALID_HANDLE;
    }
    return vmo.handle;
}

static int build_argv_buf(char* const argv[], char* buf, size_t cap,
                          size_t* len_out, uint16_t* cnt_out) {
    size_t pos = 0;
    uint16_t cnt = 0;
    if (argv) {
        while (argv[cnt]) {
            if (cnt >= 128U) return -E2BIG;
            size_t l = strlen(argv[cnt]) + 1U;
            if (l > cap - pos) return -E2BIG;
            memcpy(buf + pos, argv[cnt], l);
            pos += l;
            cnt++;
        }
    }
    if (cnt == 0) return -EINVAL;
    *len_out = pos;
    *cnt_out = cnt;
    return 0;
}

static int pack_envp(SiltExecInfoV3* info, char* const envp[]) {
    if (!envp) return 0;
    for (uint16_t i = 0; envp[i]; i++) {
        if (i >= SILT_EXEC_ENVIRONMENT_MAX) return -E2BIG;
        size_t len = strlen(envp[i]);
        if (len > UINT16_MAX
            || silt_exec_string_append(
                   info, envp[i], len, &info->environment[i].offset) < 0) {
            return -E2BIG;
        }
        info->environment[i].length = (uint16_t)len;
        info->environment_count++;
    }
    return 0;
}

typedef struct {
    char argv_buf[3072];
    char rewritten[3072];
    char current_path[NEVA_FS_PATH_MAX + 1U];
    uint8_t header[2048];
    char interp_path[128];
    char* next_argv[129];
    SiltExecInfoV3 info;
} SiltExecScratch;

long silt_sys_execve(const char* pathname, char* const argv[],
                     char* const envp[]) {
    if (!pathname) return -EFAULT;
    SiltExecScratch* sc = (SiltExecScratch*)malloc(sizeof(*sc));
    if (!sc) return -ENOMEM;

    long ret = -ENOEXEC;
    size_t argv_len = 0;
    uint16_t argv_cnt = 0;
    char* fallback_argv[2] = { (char*)(uintptr_t)pathname, NULL };
    int arc = build_argv_buf(argv ? argv : fallback_argv, sc->argv_buf,
                             sizeof(sc->argv_buf), &argv_len, &argv_cnt);
    if (arc < 0) {
        ret = arc;
        goto out;
    }

    if (strlen(pathname) >= sizeof(sc->current_path)) {
        ret = -ENAMETOOLONG;
        goto out;
    }
    strcpy(sc->current_path, pathname);

    SiltCleanup exec_guard;
    uint32_t exec_vmo = 0;
    size_t head_len = 0;
    for (unsigned depth = 0; ; depth++) {
        int resolve_err = -ENOENT;
        uint32_t mask = silt_cleanup_begin(&exec_guard);
        exec_vmo = silt_cleanup_adopt(
            &exec_guard,
            resolve_exec_vmo(sc->current_path, sc->header, sizeof(sc->header),
                             &head_len, &resolve_err));
        silt_cleanup_ready(mask);
        if (exec_vmo) break;
        silt_cleanup_end(&exec_guard);
        if (resolve_err != -ENOEXEC || head_len < 2U
            || sc->header[0] != '#' || sc->header[1] != '!') {
            ret = resolve_err;
            goto out;
        }
        if (depth == 4) {
            ret = -ELOOP;
            goto out;
        }
        size_t hdr_limit = head_len < 128U ? head_len : 128U;
        size_t end = 2;
        while (end < hdr_limit && sc->header[end]
               && sc->header[end] != '\n') {
            end++;
        }
        if (end == hdr_limit || sc->header[end] != '\n') {
            ret = -ENOEXEC;
            goto out;
        }
        while (end > 2
               && (sc->header[end - 1] == ' ' || sc->header[end - 1] == '\t')) {
            end--;
        }
        sc->header[end] = '\0';
        char* interp = (char*)sc->header + 2;
        while (*interp == ' ' || *interp == '\t') interp++;
        char* option = interp;
        while (*option && *option != ' ' && *option != '\t') option++;
        if (*option) *option++ = '\0';
        while (*option == ' ' || *option == '\t') option++;
        if (*interp != '/') {
            ret = -ENOEXEC;
            goto out;
        }

        unsigned next_cnt = 0;
        sc->next_argv[next_cnt++] = interp;
        if (*option) sc->next_argv[next_cnt++] = option;
        sc->next_argv[next_cnt++] = sc->current_path;
        size_t cursor = strlen(sc->argv_buf) + 1U;
        for (unsigned i = 1; i < argv_cnt; i++) {
            if (next_cnt >= 128U) {
                ret = -E2BIG;
                goto out;
            }
            sc->next_argv[next_cnt++] = sc->argv_buf + cursor;
            cursor += strlen(sc->argv_buf + cursor) + 1U;
        }
        sc->next_argv[next_cnt] = NULL;
        arc = build_argv_buf(sc->next_argv, sc->rewritten,
                             sizeof(sc->rewritten), &argv_len, &argv_cnt);
        if (arc < 0) {
            ret = arc;
            goto out;
        }
        strcpy(sc->current_path, interp);
        memcpy(sc->argv_buf, sc->rewritten, argv_len);
    }

    int has_interp = elf_find_interp_from_buf(
        sc->header, head_len, sc->interp_path, sizeof(sc->interp_path));
    if (has_interp == -2) {
        has_interp = elf_find_interp(
            exec_vmo, sc->interp_path, sizeof(sc->interp_path));
    }
    if (has_interp < 0) {
        silt_cleanup_end(&exec_guard);
        ret = -ENOEXEC;
        goto out;
    }

    memset(&sc->info, 0, sizeof(sc->info));
    sc->info.magic = SILT_EXEC_INFO_MAGIC;
    sc->info.version = SILT_EXEC_INFO_VERSION;
    sc->info.total_size = sizeof(sc->info);

    int rc = pack_envp(&sc->info, envp);
    if (rc == 0) rc = silt_sys_fd_export(&sc->info);
    if (rc < 0) {
        silt_cleanup_end(&exec_guard);
        ret = rc;
        goto out;
    }

    if (has_interp == 1) {
        if (sys_handle_set_flags(exec_vmo, 0) != NEVA_STATUS_OK) {
            silt_cleanup_end(&exec_guard);
            ret = -ENOEXEC;
            goto out;
        }
        sc->info.dyn_flags |= SILT_EXEC_DYN_FLAG_PRESENT;
        sc->info.dyn_exec_vmo = exec_vmo;

        int is_std_ldso = (strcmp(sc->interp_path, "/lib/ld-silt.so.1") == 0);
        if (is_std_ldso) {
            uint32_t cached_ldso = __atomic_load_n(&g_cached_ldso_vmo, __ATOMIC_ACQUIRE);
            if (cached_ldso != NEVA_INVALID_HANDLE) {
                (void)sys_exec_image(cached_ldso, sc->argv_buf, argv_len, argv_cnt,
                                     &sc->info, sizeof(sc->info));
                // Retry once after re-preparing in case pager pages were evicted.
                if (neva_prepare_exec_vmo(cached_ldso) == 0) {
                    (void)sys_exec_image(cached_ldso, sc->argv_buf, argv_len, argv_cnt,
                                         &sc->info, sizeof(sc->info));
                }
                uint32_t stale = __atomic_exchange_n(
                    &g_cached_ldso_vmo, NEVA_INVALID_HANDLE, __ATOMIC_ACQ_REL);
                if (stale) (void)sys_handle_close(stale);
            }
        }

        SiltCleanup interp_guard;
        int interp_err = -ENOENT;
        uint32_t interp_mask = silt_cleanup_begin(&interp_guard);
        uint32_t ldso_vmo = silt_cleanup_adopt(
            &interp_guard,
            resolve_exec_vmo(sc->interp_path, NULL, 0, NULL, &interp_err));
        silt_cleanup_ready(interp_mask);
        if (!ldso_vmo) {
            silt_cleanup_end(&interp_guard);
            silt_cleanup_end(&exec_guard);
            ret = interp_err ? interp_err : -ENOEXEC;
            goto out;
        }
        if (neva_prepare_exec_vmo(ldso_vmo) < 0) {
            silt_cleanup_end(&interp_guard);
            silt_cleanup_end(&exec_guard);
            ret = -ENOEXEC;
            goto out;
        }
        if (is_std_ldso) {
            // Cache prepared /lib/ld-silt.so.1 VMO (CLOEXEC) across exec/fork.
            uint32_t expected = NEVA_INVALID_HANDLE;
            if (__atomic_compare_exchange_n(
                    &g_cached_ldso_vmo, &expected, ldso_vmo, 0,
                    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                interp_guard.handle = 0;
            }
        }
        (void)sys_exec_image(ldso_vmo, sc->argv_buf, argv_len, argv_cnt,
                             &sc->info, sizeof(sc->info));
        silt_cleanup_end(&interp_guard);
    } else {
        if (neva_prepare_exec_vmo(exec_vmo) < 0) {
            silt_cleanup_end(&exec_guard);
            ret = -ENOEXEC;
            goto out;
        }
        (void)sys_exec_image(exec_vmo, sc->argv_buf, argv_len, argv_cnt,
                             &sc->info, sizeof(sc->info));
    }
    silt_cleanup_end(&exec_guard);
out:
    free(sc);
    return ret;
}

static int encode_wait_status(const NevaWaitResult* res) {
    if (res->kind == WAIT_KIND_STOPPED) {
        int lsig = silt_neva_to_linux_sig((int)(res->exit_status & 0x7FU));
        return ((lsig & 0xFF) << 8) | 0x7F;
    }
    if (res->kind == WAIT_KIND_CONTINUED) return 0xFFFF;
    if (res->termination_signal != 0) {
        return silt_neva_to_linux_sig((int)(res->termination_signal & 0x7FU)) & 0x7F;
    }
    return ((int)(res->exit_status & 0xFF)) << 8;
}

static int wait_result_matches_options(int options, const NevaWaitResult* res) {
    if (res->kind == WAIT_KIND_STOPPED) return (options & (WUNTRACED | WCONTINUED)) != 0;
    if (res->kind == WAIT_KIND_CONTINUED) return (options & WCONTINUED) != 0;
    return res->kind == WAIT_KIND_EXITED;
}

static int waitid_result_matches(int options, const NevaWaitResult* res) {
    if (res->kind == WAIT_KIND_STOPPED) return (options & WSTOPPED) != 0;
    if (res->kind == WAIT_KIND_CONTINUED) return (options & WCONTINUED) != 0;
    return res->kind == WAIT_KIND_EXITED && (options & WEXITED) != 0;
}

static void fill_waitid_siginfo(siginfo_t* infop, pid_t cpid,
                                const NevaWaitResult* res) {
    if (!infop) return;
    memset(infop, 0, sizeof(*infop));
    infop->si_signo = SIGCHLD;
    infop->si_pid = cpid;
    infop->si_uid = neva_getuid();
    if (res->kind == WAIT_KIND_STOPPED) {
        infop->si_code = CLD_STOPPED;
        infop->si_status = silt_neva_to_linux_sig((int)(res->exit_status & 0x7FU));
    } else if (res->kind == WAIT_KIND_CONTINUED) {
        infop->si_code = CLD_CONTINUED;
        infop->si_status = SIGCONT;
    } else if (res->termination_signal != 0) {
        infop->si_code = CLD_KILLED;
        infop->si_status = silt_neva_to_linux_sig((int)(res->termination_signal & 0x7FU));
    } else {
        infop->si_code = CLD_EXITED;
        infop->si_status = (int)(res->exit_status & 0xFFU);
    }
}

long silt_sys_wait4(pid_t pid, int* wstatus, int options, void* rusage) {
    if ((options & ~(WNOHANG | WUNTRACED | WCONTINUED)) != 0) {
        return -EINVAL;
    }
    if (pid == INT32_MIN) return -ESRCH;
    if (rusage) {
        size_t sz = sizeof(time_t) > sizeof(long)
            ? (18U * sizeof(long)) : sizeof(struct rusage);
        memset(rusage, 0, sz);
    }
    uint64_t deadline = (options & WNOHANG) ? 0 : NEVA_DEADLINE_INFINITE;
    uint32_t flags = WAIT_REPORT_EXITED;
    if (options & WUNTRACED) flags |= WAIT_REPORT_STOPPED;
    if (options & WCONTINUED) flags |= WAIT_REPORT_CONTINUED;
    if (options & WNOHANG) flags |= WAIT_NOHANG;

    if (pid > 0) {
        silt_sys_lock(&g_proc_lock);
        int idx = child_find(pid);
        if (idx >= 0 && g_children[idx].wait_cached
            && wait_result_matches_options(options, &g_children[idx].cached_res)) {
            NevaWaitResult cached = g_children[idx].cached_res;
            g_children[idx].wait_cached = 0;
            if (cached.kind == WAIT_KIND_EXITED) child_remove(idx);
            silt_sys_unlock(&g_proc_lock);
            if (wstatus) *wstatus = encode_wait_status(&cached);
            return (long)pid;
        }
        uint32_t handle = idx >= 0 ? g_children[idx].handle : 0;
        silt_sys_unlock(&g_proc_lock);
        if (handle) {
            NevaWaitResult res = sys_wait_capability(handle, flags, deadline);
            if (res.status == NEVA_STATUS_WOULD_BLOCK
                || res.status == NEVA_STATUS_TIMED_OUT) {
                return 0;
            }
            if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
            if (res.status != NEVA_STATUS_OK) return -ECHILD;
            if (wstatus) *wstatus = encode_wait_status(&res);
            if (res.kind == WAIT_KIND_EXITED) {
                silt_sys_lock(&g_proc_lock);
                idx = child_find(pid);
                if (idx >= 0) child_remove(idx);
                silt_sys_unlock(&g_proc_lock);
            }
            return (long)pid;
        }
        return -ECHILD;
    }

    if (pid == 0 || pid < -1) {
        pid_t req_pgid = (pid == 0) ? 0 : -pid;
        pid_t target_pgid = req_pgid;
        if (target_pgid == 0) {
            long self_pg = silt_sys_getpgid(0);
            target_pgid = self_pg > 0 ? (pid_t)self_pg : (pid_t)sys_getpid();
        }
        silt_sys_lock(&g_proc_lock);
        for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
            if (!g_children[i].in_use || !g_children[i].wait_cached) continue;
            if (g_children[i].pgid != target_pgid) continue;
            if (wait_result_matches_options(options, &g_children[i].cached_res)) {
                pid_t cpid = g_children[i].pid;
                NevaWaitResult cached = g_children[i].cached_res;
                g_children[i].wait_cached = 0;
                if (cached.kind == WAIT_KIND_EXITED) child_remove((int)i);
                silt_sys_unlock(&g_proc_lock);
                if (wstatus) *wstatus = encode_wait_status(&cached);
                return (long)cpid;
            }
        }
        silt_sys_unlock(&g_proc_lock);

        SiltCleanup cleanup;
        uint32_t group = silt_sys_group_acquire_guarded(&cleanup, req_pgid);
        if (!group) {
            silt_cleanup_end(&cleanup);
            return -ECHILD;
        }
        NevaWaitResult res = sys_wait_capability(group, flags, deadline);
        silt_cleanup_end(&cleanup);
        if (res.status == NEVA_STATUS_WOULD_BLOCK
            || res.status == NEVA_STATUS_TIMED_OUT) {
            return 0;
        }
        if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
        if (res.status != NEVA_STATUS_OK) return -ECHILD;
        if (wstatus) *wstatus = encode_wait_status(&res);
        if (res.kind == WAIT_KIND_EXITED) {
            silt_sys_lock(&g_proc_lock);
            int idx = child_find((pid_t)res.child_pid);
            if (idx >= 0) child_remove(idx);
            silt_sys_unlock(&g_proc_lock);
        }
        return (long)res.child_pid;
    }

    int n = 0;
    silt_sys_lock(&g_proc_lock);
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (!g_children[i].in_use) continue;
        if (g_children[i].wait_cached
            && wait_result_matches_options(options, &g_children[i].cached_res)) {
            pid_t cpid = g_children[i].pid;
            NevaWaitResult cached = g_children[i].cached_res;
            g_children[i].wait_cached = 0;
            if (cached.kind == WAIT_KIND_EXITED) child_remove((int)i);
            silt_sys_unlock(&g_proc_lock);
            if (wstatus) *wstatus = encode_wait_status(&cached);
            return (long)cpid;
        }
        if (g_children[i].handle) n++;
    }
    silt_sys_unlock(&g_proc_lock);
    if (n == 0) return -ECHILD;

    // Single kernel wait syscall covers both WNOHANG and blocking waitpid(-1) (SILT-H16).
    NevaWaitResult res = sys_wait_raw(0, flags, deadline);
    if (res.status == NEVA_STATUS_WOULD_BLOCK
        || res.status == NEVA_STATUS_TIMED_OUT) {
        return 0;
    }
    if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
    if (res.status != NEVA_STATUS_OK) return -ECHILD;
    if (wstatus) *wstatus = encode_wait_status(&res);
    if (res.kind == WAIT_KIND_EXITED) {
        silt_sys_lock(&g_proc_lock);
        int idx = child_find((pid_t)res.child_pid);
        if (idx >= 0) child_remove(idx);
        silt_sys_unlock(&g_proc_lock);
    }
    return (long)res.child_pid;
}

long silt_sys_waitid(int which, pid_t upid, siginfo_t* infop,
                     int options, void* rusage) {
    (void)rusage;
    if ((options & ~(WNOHANG | WNOWAIT | WEXITED | WSTOPPED | WCONTINUED)) != 0
        || (options & (WEXITED | WSTOPPED | WCONTINUED)) == 0) {
        return -EINVAL;
    }
    if (which != P_PID && which != P_ALL && which != P_PGID) return -EINVAL;
    if ((which == P_PID || which == P_PGID) && upid < 0) return -EINVAL;
    if (which == P_PID && upid == 0) return -EINVAL;

    uint32_t flags = 0;
    if (options & WEXITED) flags |= WAIT_REPORT_EXITED;
    if (options & WSTOPPED) flags |= WAIT_REPORT_STOPPED;
    if (options & WCONTINUED) flags |= WAIT_REPORT_CONTINUED;
    if (options & WNOHANG) flags |= WAIT_NOHANG;

    if (which == P_PID) {
        silt_sys_lock(&g_proc_lock);
        int idx = child_find(upid);
        if (idx < 0 || !g_children[idx].handle) {
            silt_sys_unlock(&g_proc_lock);
            return -ECHILD;
        }
        if (g_children[idx].wait_cached
            && waitid_result_matches(options, &g_children[idx].cached_res)) {
            NevaWaitResult cached = g_children[idx].cached_res;
            if ((options & WNOWAIT) == 0) {
                g_children[idx].wait_cached = 0;
                if (cached.kind == WAIT_KIND_EXITED) child_remove(idx);
            }
            silt_sys_unlock(&g_proc_lock);
            fill_waitid_siginfo(infop, upid, &cached);
            return 0;
        }
        uint32_t handle = g_children[idx].handle;
        silt_sys_unlock(&g_proc_lock);

        uint64_t deadline = (options & WNOHANG) ? 0 : NEVA_DEADLINE_INFINITE;
        NevaWaitResult res = sys_wait_capability(handle, flags, deadline);
        if (res.status == NEVA_STATUS_WOULD_BLOCK
            || res.status == NEVA_STATUS_TIMED_OUT) {
            if (infop) memset(infop, 0, sizeof(*infop));
            return 0;
        }
        if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
        if (res.status != NEVA_STATUS_OK) return -ECHILD;
        fill_waitid_siginfo(infop, upid, &res);
        silt_sys_lock(&g_proc_lock);
        idx = child_find(upid);
        if (idx >= 0) {
            if ((options & WNOWAIT) != 0) {
                g_children[idx].cached_res = res;
                g_children[idx].wait_cached = 1;
            } else if (res.kind == WAIT_KIND_EXITED) {
                child_remove(idx);
            }
        }
        silt_sys_unlock(&g_proc_lock);
        return 0;
    }

    pid_t target_pgid = upid;
    if (which == P_PGID && target_pgid == 0) {
        long self_pgid = silt_sys_getpgid(0);
        target_pgid = self_pgid > 0 ? (pid_t)self_pgid : 0;
    }

    uint32_t handles[SILT_CHILD_MAX];
    int n = 0;
    silt_sys_lock(&g_proc_lock);
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (!g_children[i].in_use) continue;
        if (which == P_PGID && target_pgid != 0 && g_children[i].pgid != target_pgid) {
            continue;
        }
        if (g_children[i].wait_cached
            && waitid_result_matches(options, &g_children[i].cached_res)) {
            pid_t cpid = g_children[i].pid;
            NevaWaitResult cached = g_children[i].cached_res;
            if ((options & WNOWAIT) == 0) {
                g_children[i].wait_cached = 0;
                if (cached.kind == WAIT_KIND_EXITED) child_remove((int)i);
            }
            silt_sys_unlock(&g_proc_lock);
            fill_waitid_siginfo(infop, cpid, &cached);
            return 0;
        }
        if (g_children[i].handle) handles[n++] = g_children[i].handle;
    }
    silt_sys_unlock(&g_proc_lock);
    if (n == 0) return -ECHILD;

    for (;;) {
        for (int i = 0; i < n; i++) {
            NevaWaitResult res = sys_wait_capability(
                handles[i], flags | WAIT_NOHANG, 0);
            if (res.status == NEVA_STATUS_OK) {
                pid_t cpid = (pid_t)res.child_pid;
                fill_waitid_siginfo(infop, cpid, &res);
                silt_sys_lock(&g_proc_lock);
                int idx = child_find(cpid);
                if (idx >= 0) {
                    if ((options & WNOWAIT) != 0) {
                        g_children[idx].cached_res = res;
                        g_children[idx].wait_cached = 1;
                    } else if (res.kind == WAIT_KIND_EXITED) {
                        child_remove(idx);
                    }
                }
                silt_sys_unlock(&g_proc_lock);
                return 0;
            }
            if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
        }
        if (options & WNOHANG) {
            if (infop) memset(infop, 0, sizeof(*infop));
            return 0;
        }
        if (which == P_ALL) {
            NevaWaitResult res = sys_wait_raw(
                0, flags & ~WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
            if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
            if (res.status != NEVA_STATUS_OK) return -ECHILD;
            pid_t cpid = (pid_t)res.child_pid;
            fill_waitid_siginfo(infop, cpid, &res);
            silt_sys_lock(&g_proc_lock);
            int idx = child_find(cpid);
            if (idx >= 0) {
                if ((options & WNOWAIT) != 0) {
                    g_children[idx].cached_res = res;
                    g_children[idx].wait_cached = 1;
                } else if (res.kind == WAIT_KIND_EXITED) {
                    child_remove(idx);
                }
            }
            silt_sys_unlock(&g_proc_lock);
            return 0;
        }
        if (n == 1) {
            NevaWaitResult res = sys_wait_capability(
                handles[0], flags & ~WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
            if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
            if (res.status != NEVA_STATUS_OK) return -ECHILD;
            pid_t cpid = (pid_t)res.child_pid;
            fill_waitid_siginfo(infop, cpid, &res);
            silt_sys_lock(&g_proc_lock);
            int idx = child_find(cpid);
            if (idx >= 0) {
                if ((options & WNOWAIT) != 0) {
                    g_children[idx].cached_res = res;
                    g_children[idx].wait_cached = 1;
                } else if (res.kind == WAIT_KIND_EXITED) {
                    child_remove(idx);
                }
            }
            silt_sys_unlock(&g_proc_lock);
            return 0;
        }
        if (which == P_PGID) {
            SiltCleanup cleanup;
            uint32_t group = silt_sys_group_acquire_guarded(
                &cleanup, upid == 0 ? 0 : target_pgid);
            if (group) {
                NevaWaitResult res = sys_wait_capability(
                    group, flags & ~WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
                silt_cleanup_end(&cleanup);
                if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
                if (res.status != NEVA_STATUS_OK) return -ECHILD;
                pid_t cpid = (pid_t)res.child_pid;
                fill_waitid_siginfo(infop, cpid, &res);
                silt_sys_lock(&g_proc_lock);
                int idx = child_find(cpid);
                if (idx >= 0) {
                    if ((options & WNOWAIT) != 0) {
                        g_children[idx].cached_res = res;
                        g_children[idx].wait_cached = 1;
                    } else if (res.kind == WAIT_KIND_EXITED) {
                        child_remove(idx);
                    }
                }
                silt_sys_unlock(&g_proc_lock);
                return 0;
            }
            silt_cleanup_end(&cleanup);
        }
        sys_sleep(5);
    }
}

int silt_linux_to_neva_sig(int sig) {
    switch (sig) {
#if !defined(__mips__)
        case 16: return 0; // Linux SIGSTKFLT (must not alias Neva SIGUSR1=16)
        case 23: return 0; // Linux SIGURG (must not alias Neva SIGTTOU=23)
#else
        case SIGEMT: return 0; // MIPS SIGEMT=7 must not alias Neva SIGBUS=7
        case SIGURG: return 0; // MIPS SIGURG=21 must not alias Neva SIGTSTP=21
#endif
        case SIGBUS: return NEVA_NATIVE_SIGBUS;
        case SIGUSR1: return NEVA_NATIVE_SIGUSR1;
        case SIGUSR2: return NEVA_NATIVE_SIGUSR2;
        case SIGCHLD: return NEVA_NATIVE_SIGCHLD;
        case SIGCONT: return NEVA_NATIVE_SIGCONT;
        case SIGSTOP: return NEVA_NATIVE_SIGSTOP;
        case SIGTSTP: return NEVA_NATIVE_SIGTSTP;
        case SIGTTIN: return NEVA_NATIVE_SIGTTIN;
        case SIGTTOU: return NEVA_NATIVE_SIGTTOU;
        case SIGXCPU: return NEVA_NATIVE_SIGXCPU;
        case SIGXFSZ: return NEVA_NATIVE_SIGXFSZ;
        case SIGVTALRM: return NEVA_NATIVE_SIGVTALRM;
        case SIGPROF: return NEVA_NATIVE_SIGPROF;
        case SIGWINCH: return NEVA_NATIVE_SIGWINCH;
        case SIGIO: return NEVA_NATIVE_SIGIO;
        case SIGPWR: return NEVA_NATIVE_SIGPWR;
        case SIGSYS: return NEVA_NATIVE_SIGSYS;
        default: return (sig > 0 && sig < 64) ? sig : 0;
    }
}

int silt_neva_to_linux_sig(int neva_sig) {
    switch (neva_sig) {
#if !defined(__mips__)
        case 10: return 0; // Unused in Neva (must not alias Linux SIGUSR1=10)
        case 12: return 0; // Unused in Neva (must not alias Linux SIGUSR2=12)
#endif
        case NEVA_NATIVE_SIGBUS: return SIGBUS;
        case NEVA_NATIVE_SIGUSR1: return SIGUSR1;
        case NEVA_NATIVE_SIGUSR2: return SIGUSR2;
        case NEVA_NATIVE_SIGCHLD: return SIGCHLD;
        case NEVA_NATIVE_SIGCONT: return SIGCONT;
        case NEVA_NATIVE_SIGSTOP: return SIGSTOP;
        case NEVA_NATIVE_SIGTSTP: return SIGTSTP;
        case NEVA_NATIVE_SIGTTIN: return SIGTTIN;
        case NEVA_NATIVE_SIGTTOU: return SIGTTOU;
        case NEVA_NATIVE_SIGXCPU: return SIGXCPU;
        case NEVA_NATIVE_SIGXFSZ: return SIGXFSZ;
        case NEVA_NATIVE_SIGVTALRM: return SIGVTALRM;
        case NEVA_NATIVE_SIGPROF: return SIGPROF;
        case NEVA_NATIVE_SIGWINCH: return SIGWINCH;
        case NEVA_NATIVE_SIGIO: return SIGIO;
        case NEVA_NATIVE_SIGPWR: return SIGPWR;
        case NEVA_NATIVE_SIGSYS: return SIGSYS;
        default: return (neva_sig > 0 && neva_sig < 64) ? neva_sig : 0;
    }
}

uint64_t silt_linux_to_neva_sigmask(uint64_t linux_mask) {
    uint32_t bits = (uint32_t)(linux_mask & 0x7FFFFFFFULL);
    uint64_t out = (linux_mask & 0x7FFFFFFF80000000ULL) << 1;
    while (bits != 0U) {
        int s = __builtin_ctz(bits) + 1;
        bits &= bits - 1U;
        int ns = silt_linux_to_neva_sig(s);
        if (ns > 0 && ns < 64) out |= (1ULL << (unsigned int)ns);
    }
    return out;
}

static uint64_t silt_neva_to_linux_sigmask(uint64_t neva_mask) {
    uint32_t bits = (uint32_t)(neva_mask & 0xFFFFFFFEULL);
    uint64_t out = (neva_mask & 0xFFFFFFFF00000000ULL) >> 1;
    while (bits != 0U) {
        int ns = __builtin_ctz(bits);
        bits &= bits - 1U;
        int ls = silt_neva_to_linux_sig(ns);
        if (ls > 0 && ls < 64) out |= (1ULL << (unsigned int)(ls - 1));
    }
    return out;
}

static void silt_signal_trampoline(int neva_sig) {
    int linux_sig = silt_neva_to_linux_sig(neva_sig);
    if (linux_sig <= 0 || linux_sig >= 64) return;
    void (*fn)(int) = g_user_handlers[linux_sig];
    unsigned long flags = g_user_sigflags[linux_sig];
    if ((flags & SA_RESETHAND) != 0) {
        g_user_handlers[linux_sig] = NULL;
        g_user_sigflags[linux_sig] = 0;
        (void)neva_signal_action(neva_sig, 0, 0, 1, NULL);
    }
    if (!fn) return;
    if ((flags & SA_SIGINFO) != 0) {
        siginfo_t si = { .si_signo = linux_sig };
        ucontext_t uc = { 0 };
        uint64_t umask = t_user_sigmask;
        memcpy(&uc.uc_sigmask, &umask,
               sizeof(uc.uc_sigmask) < sizeof(umask)
                   ? sizeof(uc.uc_sigmask) : sizeof(umask));
        void (*si_fn)(int, siginfo_t*, void*) = NULL;
        uintptr_t raw = (uintptr_t)fn;
        memcpy(&si_fn, &raw, sizeof(si_fn));
        if (linux_sig == 33) t_in_sigcancel++;
        si_fn(linux_sig, &si, &uc);
        if (linux_sig == 33) t_in_sigcancel--;
        return;
    }
    fn(linux_sig);
}

static uint32_t proc_handle_for(pid_t pid) {
    if (pid == 0 || pid == (pid_t)sys_getpid()) {
        uint32_t h = __atomic_load_n(&g_self_proc_handle, __ATOMIC_ACQUIRE);
        if (__builtin_expect(h != NEVA_INVALID_HANDLE, 1)) return h;
        NevaStartupHandleV1 rec;
        if (neva_startup_find("process", &rec) == NEVA_STATUS_OK && rec.handle) {
            __atomic_store_n(&g_self_proc_handle, rec.handle, __ATOMIC_RELEASE);
            return rec.handle;
        }
        return NEVA_INVALID_HANDLE;
    }
    silt_sys_lock(&g_proc_lock);
    int idx = child_find(pid);
    uint32_t h = idx >= 0 ? g_children[idx].handle : NEVA_INVALID_HANDLE;
    silt_sys_unlock(&g_proc_lock);
    return h;
}

void silt_sys_own_group_invalidate(void) {
    uint32_t old = __atomic_exchange_n(
        &g_self_pgroup_handle, NEVA_INVALID_HANDLE, __ATOMIC_ACQ_REL);
    if (old) (void)sys_handle_close(old);
}

uint32_t silt_sys_own_group_handle(void) {
    uint32_t h = __atomic_load_n(&g_self_pgroup_handle, __ATOMIC_ACQUIRE);
    if (__builtin_expect(h != NEVA_INVALID_HANDLE, 1)) return h;
    uint32_t proc = proc_handle_for(0);
    if (!proc) return NEVA_INVALID_HANDLE;
    int64_t g = (int64_t)sys_rpc(proc, PROCESS_RPC_DUP_GROUP, 0, 0);
    if (g <= 0 || g > UINT32_MAX) return NEVA_INVALID_HANDLE;
    uint32_t fresh = (uint32_t)g;
    if (sys_handle_set_flags(fresh, HANDLE_FLAG_CLOEXEC) != NEVA_STATUS_OK) {
        (void)sys_handle_close(fresh);
        return NEVA_INVALID_HANDLE;
    }
    uint32_t expected = NEVA_INVALID_HANDLE;
    if (!__atomic_compare_exchange_n(&g_self_pgroup_handle, &expected, fresh, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        (void)sys_handle_close(fresh);
        return expected;
    }
    return fresh;
}

long silt_sys_getppid(void) {
    uint32_t h = proc_handle_for(0);
    NevaProcessInfoV1 info = { 0 };
    if (!h || (NevaStatus)(int64_t)sys_rpc(
            h, PROCESS_RPC_QUERY, (uint64_t)(uintptr_t)&info, sizeof(info))
        != NEVA_STATUS_OK) {
        return 0;
    }
    return (long)info.parent_process_id;
}

static uint32_t silt_sys_group_acquire(pid_t process_group) {
    uint32_t process = proc_handle_for(0);
    if (process_group != 0
        && (int64_t)sys_rpc(process, PROCESS_RPC_GETPGID, 0, 0) != process_group) {
        process = 0;
        for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
            uint32_t child = g_children[i].in_use ? g_children[i].handle : 0;
            if (child && (int64_t)sys_rpc(child, PROCESS_RPC_GETPGID, 0, 0) == process_group) {
                process = child;
                break;
            }
        }
    }
    uint32_t selector = process ? 0U : (uint32_t)process_group;
    if (!process) process = proc_handle_for(0);
    int64_t group = process
        ? (int64_t)sys_rpc(process, PROCESS_RPC_DUP_GROUP, selector, 0) : 0;
    return (group > 0 && group <= UINT32_MAX) ? (uint32_t)group : 0;
}

uint32_t silt_sys_group_acquire_guarded(SiltCleanup* cleanup, pid_t process_group) {
    uint32_t mask = silt_cleanup_begin(cleanup);
    (void)silt_cleanup_adopt(cleanup, silt_sys_group_acquire(process_group));
    silt_cleanup_ready(mask);
    return cleanup->handle;
}

long silt_sys_kill(pid_t pid, int sig) {
    if (sig < 0 || sig >= 64) return -EINVAL;
    int neva_sig = silt_linux_to_neva_sig(sig);
    if (pid <= 0 && pid != -1 && pid != INT32_MIN) {
        pid_t pg = -pid;
        SiltCleanup cleanup;
        uint32_t group = silt_sys_group_acquire_guarded(&cleanup, pg);
        if (!group) {
            silt_cleanup_end(&cleanup);
            return -ESRCH;
        }
        NevaProcessGroupInfoV1 info = { 0 };
        NevaStatus st = (NevaStatus)(int64_t)sys_rpc(
            group, PROCESS_GROUP_RPC_QUERY, (uint64_t)(uintptr_t)&info, sizeof(info));
        if (st == NEVA_STATUS_OK) {
            st = (NevaStatus)(int64_t)sys_rpc(
                group, PROCESS_GROUP_RPC_SIGNAL, (uint64_t)neva_sig, info.generation);
        }
        silt_cleanup_end(&cleanup);
        return st == NEVA_STATUS_OK ? 0 : -ESRCH;
    }
    if (pid <= 0) return -ENOSYS;
    if (pid == (pid_t)sys_getpid()) {
        uint32_t h = proc_handle_for(0);
        if (!h) return -ESRCH;
        NevaStatus st = (NevaStatus)(int64_t)sys_rpc(
            h, PROCESS_RPC_SIGNAL, (uint64_t)neva_sig, 0);
        if (st == NEVA_STATUS_OK) return 0;
        return st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -ESRCH;
    }
    uint32_t child_handle = proc_handle_for(pid);
    if (child_handle) {
        NevaStatus st = (NevaStatus)(int64_t)sys_rpc(
            child_handle, PROCESS_RPC_SIGNAL, (uint64_t)neva_sig, 0);
        if (st == NEVA_STATUS_OK) return 0;
        return st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL
            : st == NEVA_STATUS_ACCESS_DENIED ? -EPERM : -ESRCH;
    }
    int rc = sys_kill((uint32_t)pid, neva_sig);
    if (rc == 0) return 0;
    return rc == NEVA_STATUS_ACCESS_DENIED ? -EPERM
        : rc == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -ESRCH;
}

long silt_sys_tgkill(pid_t tgid, pid_t tid, int sig) {
    if (sig < 0 || sig >= 64 || tid <= 0 || tgid < 0) return -EINVAL;
    // Prevent musl's cancel_handler() self-requeue from re-entering itself
    // infinitely when Neva's sigreturn restores the saved mask rather than
    // uc->uc_sigmask; any interrupted cancellation point still returns -EINTR
    // into __syscall_cp_c() -> __cancel() -> pthread_exit(PTHREAD_CANCELED).
    if (t_in_sigcancel > 0 && sig == 33 && tid == (pid_t)sys_gettid()) {
        return 0;
    }
    int neva_sig = (sig == 0) ? 0 : silt_linux_to_neva_sig(sig);
    if (sig > 0 && neva_sig == 0) return 0;
    NevaStatus st = neva_tgkill((uint32_t)tgid, (uint32_t)tid, neva_sig);
    if (st == NEVA_STATUS_OK) return 0;
    if (st == NEVA_STATUS_NOT_SUPPORTED) {
        return silt_sys_kill(tgid > 0 ? tgid : tid, sig);
    }
    return st == NEVA_STATUS_ACCESS_DENIED ? -EPERM
        : st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -ESRCH;
}

#if defined(__mips__)
typedef struct {
    unsigned flags;
    void (*handler)(int);
    unsigned long mask[4];
    void* unused;
} SiltKSigaction;
#else
typedef struct {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
} SiltKSigaction;
#endif

long silt_sys_rt_sigaction(int sig, const void* act, void* oldact,
                           size_t sigsetsize) {
    if (sig <= 0 || sig >= 64 || sigsetsize < sizeof(uint64_t)) return -EINVAL;
    const SiltKSigaction* in = (const SiltKSigaction*)act;
    SiltKSigaction* out = (SiltKSigaction*)oldact;
    if (in && (sig == SIGKILL || sig == SIGSTOP)) return -EINVAL;

    int neva_sig = silt_linux_to_neva_sig(sig);
    if (neva_sig <= 0 || neva_sig >= 64) {
        if (out) memset(out, 0, sizeof(*out));
        return 0;
    }
    uint64_t in_mask = 0;
    if (in) memcpy(&in_mask, &in->mask, sizeof(in_mask));
    uint64_t new_mask = in ? silt_linux_to_neva_sigmask(in_mask) : 0ULL;
    uint64_t old_mask = 0ULL;

    void (*prev_user)(int) = g_user_handlers[sig];
    unsigned long prev_flags = g_user_sigflags[sig];

    uint64_t new_h = 0ULL;
    if (in) {
        if ((uintptr_t)in->handler == (uintptr_t)SIG_DFL
            || (uintptr_t)in->handler == (uintptr_t)SIG_IGN) {
            new_h = (uint64_t)(uintptr_t)in->handler;
            g_user_handlers[sig] = NULL;
            g_user_sigflags[sig] = 0;
        } else {
            g_user_handlers[sig] = in->handler;
            g_user_sigflags[sig] = in->flags;
            new_h = (uint64_t)(uintptr_t)silt_signal_trampoline;
        }
    }

    uint64_t prev = neva_signal_action(
        neva_sig, new_h, new_mask, in != NULL, out ? &old_mask : NULL);
    if (prev == (uint64_t)-1) {
        if (in) {
            g_user_handlers[sig] = prev_user;
            g_user_sigflags[sig] = prev_flags;
        }
        return -EINVAL;
    }
    if (out) {
        memset(out, 0, sizeof(*out));
        if (prev == (uint64_t)(uintptr_t)silt_signal_trampoline) {
            out->handler = prev_user;
            out->flags = prev_flags;
        } else {
            out->handler = (void (*)(int))(uintptr_t)prev;
            out->flags = 0;
        }
        uint64_t lmask = silt_neva_to_linux_sigmask(old_mask);
        memcpy(&out->mask, &lmask, sizeof(lmask));
    }
    return 0;
}

long silt_sys_rt_sigprocmask(int how, const sigset_t* set, sigset_t* oldset,
                             size_t sigsetsize) {
    if (sigsetsize < sizeof(uint64_t)) return -EINVAL;
    size_t copy_bytes = sigsetsize < sizeof(sigset_t)
        ? sigsetsize : sizeof(sigset_t);
    uint64_t unblockable = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
    uint64_t watched = silt_sys_signalfd_watched_mask();

    // Fast path: SIG_SETMASK with oldset == NULL needs only 1 syscall.
    if (!oldset && set && how == SIG_SETMASK) {
        uint64_t incoming = 0;
        memcpy(&incoming, set, sizeof(incoming));
        incoming &= ~unblockable;
        t_user_sigmask = incoming;
        uint64_t kernel_mask = silt_linux_to_neva_sigmask(incoming & ~watched);
        (void)silt_neva_signal_mask(2 /* SIG_SETMASK */, kernel_mask);
        return 0;
    }

    uint64_t u_mask = t_user_sigmask;
    uint64_t kmask = silt_neva_signal_mask(3, 0);
    uint64_t live_mask = (silt_neva_to_linux_sigmask(kmask) | (u_mask & watched))
                         & ~unblockable;
    if (oldset) {
        memset(oldset, 0, copy_bytes);
        memcpy(oldset, &live_mask,
               copy_bytes < sizeof(live_mask) ? copy_bytes : sizeof(live_mask));
    }

    if (set) {
        uint64_t incoming = 0;
        memcpy(&incoming, set, sizeof(incoming));
        incoming &= ~unblockable;
        uint64_t cur = live_mask;
        if (how == SIG_BLOCK) cur |= incoming;
        else if (how == SIG_UNBLOCK) cur &= ~incoming;
        else if (how == SIG_SETMASK) cur = incoming;
        else return -EINVAL;
        cur &= ~unblockable;
        t_user_sigmask = cur;
        uint64_t kernel_mask = silt_linux_to_neva_sigmask(cur & ~watched);
        (void)silt_neva_signal_mask(2 /* SIG_SETMASK */, kernel_mask);
    }
    return 0;
}

long silt_sys_rt_sigsuspend(const sigset_t* mask, size_t sigsetsize) {
    if (!mask || sigsetsize < sizeof(uint64_t)) return -EINVAL;
    uint64_t m = 0;
    memcpy(&m, mask, sizeof(m));
    (void)silt_neva_signal_suspend(
        silt_linux_to_neva_sigmask(m & ~silt_sys_signalfd_watched_mask()));
    return -EINTR;
}

long silt_sys_rt_sigpending(sigset_t* set, size_t sigsetsize) {
    if (!set) return -EFAULT;
    if (sigsetsize < sizeof(uint64_t)) return -EINVAL;
    size_t copy_bytes = sigsetsize < sizeof(sigset_t)
        ? sigsetsize : sizeof(sigset_t);
    uint64_t raw = neva_signal_pending();
    if ((int64_t)raw < 0 && (int64_t)raw >= -4095) raw = 0ULL;
    uint64_t lmask = silt_neva_to_linux_sigmask(raw);
    memset(set, 0, copy_bytes);
    memcpy(set, &lmask,
           copy_bytes < sizeof(lmask) ? copy_bytes : sizeof(lmask));
    return 0;
}

long silt_sys_sigaltstack(const stack_t* ss, stack_t* old_ss) {
    NevaSignalAltStackV1 next = { 0 };
    NevaSignalAltStackV1 prev = { 0 };
    if (ss) {
        if ((ss->ss_flags & ~(SS_DISABLE | SS_ONSTACK)) != 0) return -EINVAL;
        if ((ss->ss_flags & SS_DISABLE) == 0 && ss->ss_size < NEVA_MINSIGSTKSZ) {
            return -ENOMEM;
        }
        next.magic = NEVA_SIGALTSTACK_MAGIC;
        next.version = NEVA_SIGALTSTACK_VERSION;
        next.size = (uint16_t)sizeof(next);
        next.sp = (uint64_t)(uintptr_t)ss->ss_sp;
        next.size_bytes = (uint64_t)ss->ss_size;
        next.flags = ((ss->ss_flags & SS_DISABLE) ? NEVA_SS_DISABLE : 0U)
            | ((ss->ss_flags & SS_ONSTACK) ? NEVA_SS_ONSTACK : 0U);
    }
    NevaStatus st = neva_signal_altstack(
        ss ? &next : NULL, old_ss ? &prev : NULL);
    if (st == NEVA_STATUS_NOT_SUPPORTED) {
        if (old_ss) {
            memset(old_ss, 0, sizeof(*old_ss));
            old_ss->ss_flags = SS_DISABLE;
        }
        return 0;
    }
    if (st != NEVA_STATUS_OK) {
        if (st == NEVA_STATUS_BUSY || st == NEVA_STATUS_ACCESS_DENIED) return -EPERM;
        if (st == NEVA_STATUS_NO_MEMORY) return -ENOMEM;
        if (st == NEVA_STATUS_FAULT) return -EFAULT;
        return -EINVAL;
    }
    if (old_ss) {
        memset(old_ss, 0, sizeof(*old_ss));
        old_ss->ss_sp = (void*)(uintptr_t)prev.sp;
        old_ss->ss_size = (size_t)prev.size_bytes;
        old_ss->ss_flags = ((prev.flags & NEVA_SS_DISABLE) ? SS_DISABLE : 0)
            | ((prev.flags & NEVA_SS_ONSTACK) ? SS_ONSTACK : 0);
    }
    return 0;
}

static long process_group_error(int64_t status) {
    return status == NEVA_STATUS_ACCESS_DENIED ? -EPERM
        : status == NEVA_STATUS_BUSY ? -EACCES
        : status == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL
        : (status == NEVA_STATUS_NO_MEMORY || status == NEVA_STATUS_LIMIT_REACHED)
            ? -EAGAIN : -ESRCH;
}

long silt_sys_setpgid(pid_t pid, pid_t pgid) {
    if (pid < 0 || pgid < 0) return -EINVAL;
    uint32_t h = proc_handle_for(pid);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_SETPGID, (uint64_t)pgid, 0);
    if (r == NEVA_STATUS_OK) {
        if (pid == 0 || pid == (pid_t)sys_getpid()) {
            silt_sys_own_group_invalidate();
        } else {
            silt_sys_lock(&g_proc_lock);
            int idx = child_find(pid);
            if (idx >= 0) g_children[idx].pgid = (pgid == 0) ? pid : pgid;
            silt_sys_unlock(&g_proc_lock);
        }
        return 0;
    }
    return process_group_error(r);
}

long silt_sys_getpgid(pid_t pid) {
    if (pid < 0) return -EINVAL;
    uint32_t h = proc_handle_for(pid);
    uint32_t selector = h ? 0U : (uint32_t)pid;
    if (!h && pid > 0) h = proc_handle_for(0);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_GETPGID, selector, 0);
    return r > 0 ? (long)r : process_group_error(r);
}

long silt_sys_setsid(void) {
    uint32_t h = proc_handle_for(0);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_SETSID, 0, 0);
    if (r > 0) {
        silt_sys_own_group_invalidate();
        return (long)r;
    }
    return process_group_error(r);
}

long silt_sys_getsid(pid_t pid) {
    if (pid < 0) return -EINVAL;
    uint32_t h = proc_handle_for(pid);
    uint32_t selector = h ? 0U : (uint32_t)pid;
    if (!h && pid > 0) h = proc_handle_for(0);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_GETSID, selector, 0);
    return r > 0 ? (long)r : process_group_error(r);
}

long silt_sys_getgroups(int size, gid_t list[]) {
    if (size < 0 || (size > 0 && !list)) return -EINVAL;
    uint16_t compact[16];
    int count = neva_getgroups(compact, size > 16 ? 16 : size);
    if (count < 0) return -EINVAL;
    for (int i = 0; i < count; i++) list[i] = compact[i];
    return count;
}

long silt_sys_setgroups(size_t size, const gid_t list[]) {
    if (neva_geteuid() != 0U) return -EPERM;
    if (size > 0U && !list) return -EFAULT;
    if (size > 16U) return -EINVAL;

    uint16_t compact[16];
    for (size_t i = 0; i < size; i++) {
        if (list[i] > UINT16_MAX) return -EINVAL;
        compact[i] = (uint16_t)list[i];
    }

    // Attempt the real kernel syscall first (when supported).
    if (neva_setgroups(compact, (int)size) == 0) {
        return 0;
    }

    // Kernel cannot mutate supplementary groups yet. Verify against the actual
    // kernel group list so we never silently claim to have cleared or changed
    // supplementary groups that remain active.
    uint16_t current[16];
    int cur_count = neva_getgroups(current, 16);
    if (cur_count < 0) return -ENOSYS;

    if (size == 0U) {
        return cur_count == 0 ? 0 : -ENOSYS;
    }
    if (size == 1U && list[0] == (gid_t)neva_getegid()) {
        if (cur_count == 0 || (cur_count == 1 && current[0] == compact[0])) {
            return 0;
        }
        return -ENOSYS;
    }
    if ((size_t)cur_count == size) {
        int all_match = 1;
        for (size_t i = 0; i < size; i++) {
            int found = 0;
            for (int j = 0; j < cur_count; j++) {
                if (current[j] == compact[i]) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                all_match = 0;
                break;
            }
        }
        if (all_match) return 0;
    }
    return -ENOSYS;
}

long silt_sys_setresuid(uid_t ruid, uid_t euid, uid_t suid) {
    if ((ruid != (uid_t)-1 && ruid > UINT16_MAX)
        || (euid != (uid_t)-1 && euid > UINT16_MAX)
        || (suid != (uid_t)-1 && suid > UINT16_MAX)) {
        return -EINVAL;
    }
    if (ruid != (uid_t)-1 && ruid != neva_getuid()) {
        NevaStatus st = neva_setuid((uint16_t)ruid);
        if (st != NEVA_STATUS_OK) {
            return st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EPERM;
        }
    }
    if (euid != (uid_t)-1 && euid != neva_geteuid()) {
        NevaStatus st = neva_seteuid((uint16_t)euid);
        if (st != NEVA_STATUS_OK) {
            return st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EPERM;
        }
    }
    return 0;
}

long silt_sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid) {
    if ((rgid != (gid_t)-1 && rgid > UINT16_MAX)
        || (egid != (gid_t)-1 && egid > UINT16_MAX)
        || (sgid != (gid_t)-1 && sgid > UINT16_MAX)) {
        return -EINVAL;
    }
    if (rgid != (gid_t)-1 && rgid != neva_getgid()) {
        NevaStatus st = neva_setgid((uint16_t)rgid);
        if (st != NEVA_STATUS_OK) {
            return st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EPERM;
        }
    }
    if (egid != (gid_t)-1 && egid != neva_getegid()) {
        NevaStatus st = neva_setegid((uint16_t)egid);
        if (st != NEVA_STATUS_OK) {
            return st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EPERM;
        }
    }
    return 0;
}

long silt_sys_futex(volatile int* uaddr, int op, int val,
                    uintptr_t arg4, volatile int* uaddr2, int val3) {
    if (!uaddr) return -EFAULT;
    int cmd = op & 0x7F;
    uint32_t priv = (op & 128) ? NEVA_FUTEX_PRIVATE : 0U;
    if (cmd == 0 /* FUTEX_WAIT */ || cmd == 9 /* FUTEX_WAIT_BITSET */) {
        if (cmd == 9 && val3 == 0) return -EINVAL;
        uint64_t deadline_ns = NEVA_DEADLINE_INFINITE;
        const struct timespec* ts = (const struct timespec*)arg4;
        if (ts) {
            if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) {
                return -EINVAL;
            }
            if ((uint64_t)ts->tv_sec >= (UINT64_MAX - 1000000000ULL) / 1000000000ULL) {
                deadline_ns = NEVA_DEADLINE_INFINITE;
            } else {
                uint64_t ts_ns = (uint64_t)ts->tv_sec * 1000000000ULL
                    + (uint64_t)ts->tv_nsec;
                if (cmd == 0) {
                    deadline_ns = silt_sys_now_ns() + ts_ns;
                } else if ((op & 256) != 0 /* FUTEX_CLOCK_REALTIME */) {
                    struct timespec rt_now = { 0 };
                    (void)silt_sys_clock_gettime(CLOCK_REALTIME, &rt_now);
                    uint64_t rt_ns = (uint64_t)rt_now.tv_sec * 1000000000ULL
                        + (uint64_t)rt_now.tv_nsec;
                    uint64_t mono_now = silt_sys_now_ns();
                    deadline_ns = ts_ns > rt_ns
                        ? mono_now + (ts_ns - rt_ns) : mono_now;
                } else {
                    deadline_ns = ts_ns;
                }
            }
        }
        int64_t rc = sys_futex(
            (uintptr_t)uaddr, NEVA_FUTEX_WAIT | priv, (uint32_t)val,
            deadline_ns, 0, 0);
        if (rc == NEVA_STATUS_OK) return 0;
        if (rc == NEVA_STATUS_WOULD_BLOCK) return -EAGAIN;
        if (rc == NEVA_STATUS_TIMED_OUT) return -ETIMEDOUT;
        if (rc == NEVA_STATUS_INTERRUPTED) return -EINTR;
        if (rc == NEVA_STATUS_FAULT) return -EFAULT;
        return -EINVAL;
    }
    if (cmd == 1 /* FUTEX_WAKE */ || cmd == 10 /* FUTEX_WAKE_BITSET */) {
        if (cmd == 10 && val3 == 0) return -EINVAL;
        int64_t rc = sys_futex(
            (uintptr_t)uaddr, NEVA_FUTEX_WAKE | priv, (uint32_t)val, 0, 0, 0);
        if (rc >= 0) return (long)rc;
        return rc == NEVA_STATUS_FAULT ? -EFAULT : -EINVAL;
    }
    if (cmd == 3 /* FUTEX_REQUEUE */) {
        if (!uaddr2) return -EFAULT;
        int64_t rc = sys_futex(
            (uintptr_t)uaddr, NEVA_FUTEX_REQUEUE | priv, (uint32_t)val,
            (uint64_t)arg4, (uintptr_t)uaddr2, 0);
        if (rc >= 0) return (long)rc;
        return rc == NEVA_STATUS_FAULT ? -EFAULT : -EINVAL;
    }
    if (cmd == 4 /* FUTEX_CMP_REQUEUE */) {
        if (!uaddr2) return -EFAULT;
        int64_t rc = sys_futex(
            (uintptr_t)uaddr, NEVA_FUTEX_CMP_REQUEUE | priv, (uint32_t)val,
            (uint64_t)arg4, (uintptr_t)uaddr2, (uint32_t)val3);
        if (rc >= 0) return (long)rc;
        if (rc == NEVA_STATUS_WOULD_BLOCK) return -EAGAIN;
        return rc == NEVA_STATUS_FAULT ? -EFAULT : -EINVAL;
    }
    if (cmd == 6 /* FUTEX_LOCK_PI */ || cmd == 7 /* FUTEX_UNLOCK_PI */
        || cmd == 8 /* FUTEX_TRYLOCK_PI */ || cmd == 11 /* FUTEX_WAIT_REQUEUE_PI */
        || cmd == 12 /* FUTEX_CMP_REQUEUE_PI */ || cmd == 13 /* FUTEX_LOCK_PI2 */) {
        return -ENOTSUP;
    }
    return -ENOSYS;
}

long silt_sys_prctl(int option, unsigned long arg2, unsigned long arg3,
                    unsigned long arg4, unsigned long arg5) {
    (void)arg3;
    (void)arg4;
    (void)arg5;
    switch (option) {
        case 3 /* PR_GET_DUMPABLE */:
            return 1;
        case 4 /* PR_SET_DUMPABLE */:
            return 0;
        case 15 /* PR_SET_NAME */: {
            const char* src = (const char*)(uintptr_t)arg2;
            if (!src) return -EFAULT;
            uint32_t tid = (uint32_t)sys_gettid();
            silt_sys_lock(&g_proc_lock);
            int slot = -1;
            int free_slot = -1;
            for (uint32_t i = 0; i < SILT_THREAD_NAME_MAX; i++) {
                if (g_thread_names[i].tid == tid) {
                    slot = (int)i;
                    break;
                }
                if (g_thread_names[i].tid == 0 && free_slot < 0) {
                    free_slot = (int)i;
                }
            }
            if (slot < 0) {
                slot = free_slot >= 0 ? free_slot
                                      : (int)(tid % SILT_THREAD_NAME_MAX);
            }
            g_thread_names[slot].tid = tid;
            size_t len = strnlen(src, 15U);
            memset(g_thread_names[slot].name, 0, sizeof(g_thread_names[slot].name));
            memcpy(g_thread_names[slot].name, src, len);
            silt_sys_unlock(&g_proc_lock);
            (void)silt_sys_proc_set_comm(g_thread_names[slot].name, len);
            return 0;
        }
        case 16 /* PR_GET_NAME */: {
            char* dst = (char*)(uintptr_t)arg2;
            if (!dst) return -EFAULT;
            uint32_t tid = (uint32_t)sys_gettid();
            silt_sys_lock(&g_proc_lock);
            int slot = -1;
            for (uint32_t i = 0; i < SILT_THREAD_NAME_MAX; i++) {
                if (g_thread_names[i].tid == tid) {
                    slot = (int)i;
                    break;
                }
            }
            if (slot >= 0) {
                memcpy(dst, g_thread_names[slot].name, 16U);
            } else {
                memset(dst, 0, 16U);
            }
            silt_sys_unlock(&g_proc_lock);
            return 0;
        }
        case 38 /* PR_SET_NO_NEW_PRIVS */:
        case 39 /* PR_GET_NO_NEW_PRIVS */:
            return 0;
        default:
            return -EINVAL;
    }
}
