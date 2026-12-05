#include "silt_sys_internal.h"

#include <sched.h>
#include <string.h>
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

#define SILT_CHILD_MAX 32U

typedef struct {
    int in_use;
    pid_t pid;
    uint32_t handle;
} SiltSysChild;

static SiltSysChild g_children[SILT_CHILD_MAX];
static sigset_t g_user_sigmask;

static int child_insert(pid_t pid, uint32_t handle) {
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (!g_children[i].in_use) {
            g_children[i] = (SiltSysChild){ .in_use = 1, .pid = pid, .handle = handle };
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
    g_children[idx] = (SiltSysChild){ 0 };
}

void silt_sys_children_clear_in_child(void) {
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (g_children[i].in_use && g_children[i].handle) {
            (void)sys_handle_close(g_children[i].handle);
        }
        g_children[i] = (SiltSysChild){ 0 };
    }
}

long silt_sys_clone(unsigned long flags, void* stack, int* ptid, void* tls,
                    int* ctid) {
    (void)stack; (void)ptid; (void)tls; (void)ctid;
    if ((flags & CLONE_THREAD) != 0) return -ENOSYS;

    NevaForkResult res = sys_fork_capability_flags(NEVA_FORK_START_SUSPENDED);
    if (res.child_pid == 0) {
        silt_sys_children_clear_in_child();
        return 0;
    }
    if (res.child_pid < 0 || !res.child_process_handle) {
        if (res.child_process_handle) (void)sys_handle_close(res.child_process_handle);
        return -EAGAIN;
    }
    if (res.child_pid > INT32_MAX
        || child_insert((pid_t)res.child_pid, res.child_process_handle) < 0) {
        (void)sys_rpc(res.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        (void)sys_wait_capability(res.child_process_handle, WAIT_REPORT_EXITED,
                                  NEVA_DEADLINE_INFINITE);
        (void)sys_handle_close(res.child_process_handle);
        return -EAGAIN;
    }
    silt_sys_fd_after_fork_parent();
    if ((NevaStatus)(int64_t)sys_rpc(
            res.child_process_handle, PROCESS_RPC_RESUME, 0, 0) != NEVA_STATUS_OK) {
        int idx = child_find((pid_t)res.child_pid);
        (void)sys_rpc(res.child_process_handle, PROCESS_RPC_TERMINATE, 127, 0);
        (void)sys_wait_capability(res.child_process_handle, WAIT_REPORT_EXITED,
                                  NEVA_DEADLINE_INFINITE);
        if (idx >= 0) child_remove(idx);
        return -EAGAIN;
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

static int elf_find_interp(uint32_t vmo, char* out, size_t cap) {
    if (!vmo || !out || cap < 2U) return -1;
    int64_t page0_raw = sys_mmap_raw(
        NULL, USER_PAGE_SIZE, VM_PROT_READ, VM_MAP_PRIVATE | VM_MAP_DONTFORK,
        vmo, 0);
    if (page0_raw < (int64_t)USER_MMAP_BASE) return -1;
    const uint8_t* page0 = (const uint8_t*)(uintptr_t)page0_raw;

    SiltElf64Ehdr hdr;
    memcpy(&hdr, page0, sizeof(hdr));
    if (hdr.e_ident[0] != 0x7FU || hdr.e_ident[1] != 'E'
        || hdr.e_ident[2] != 'L' || hdr.e_ident[3] != 'F'
        || hdr.e_ident[4] != 2U || hdr.e_ident[5] != 1U
        || hdr.e_phentsize != sizeof(SiltElf64Phdr)
        || hdr.e_phnum == 0 || hdr.e_phnum > 64U
        || hdr.e_phoff > USER_PAGE_SIZE
        || (uint64_t)hdr.e_phnum * sizeof(SiltElf64Phdr)
               > USER_PAGE_SIZE - hdr.e_phoff) {
        (void)sys_munmap((void*)(uintptr_t)page0_raw, USER_PAGE_SIZE);
        return -1;
    }

    int found = 0;
    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        SiltElf64Phdr ph;
        memcpy(&ph, page0 + hdr.e_phoff + (uint64_t)i * sizeof(ph), sizeof(ph));
        if (ph.p_type == 3U /* PT_INTERP */) {
            if (ph.p_filesz == 0 || ph.p_filesz > cap
                || ph.p_offset > USER_PAGE_SIZE
                || ph.p_filesz > USER_PAGE_SIZE - ph.p_offset) {
                (void)sys_munmap((void*)(uintptr_t)page0_raw, USER_PAGE_SIZE);
                return -1;
            }
            memcpy(out, page0 + ph.p_offset, (size_t)ph.p_filesz);
            out[ph.p_filesz - 1U] = '\0';
            found = 1;
            break;
        }
    }
    (void)sys_munmap((void*)(uintptr_t)page0_raw, USER_PAGE_SIZE);
    return found ? 1 : 0;
}

static uint32_t resolve_exec_vmo(const char* path, char hdr[128]) {
    char norm[NEVA_FS_PATH_MAX + 1U];
    if (silt_sys_normalize_path(path, norm) < 0) return NEVA_INVALID_HANDLE;
    NevaServiceResult file = silt_sys_resolve_path(
        norm, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_EXECUTE_MAP
            | HANDLE_RIGHT_METADATA_READ);
    if (file.status != NEVA_STATUS_OK || !file.handle) return NEVA_INVALID_HANDLE;

    NevaRemoteFileInfoV1 finfo = { 0 };
    if (silt_sys_query_file(file.handle, &finfo) < 0
        || (finfo.mode & 0111U) == 0) {
        (void)sys_handle_close(file.handle);
        return NEVA_INVALID_HANDLE;
    }
    if (hdr) {
        memset(hdr, 0, 128);
        uint32_t shm = sys_shm_create(USER_PAGE_SIZE);
        void* mapping = shm ? sys_shm_map(shm) : (void*)-1;
        uint32_t transfer = mapping != (void*)-1 ? sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER) : 0;
        if (transfer) {
            NevaFileIoV1 req = {
                .magic = NEVA_FILE_IO_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(req),
                .offset = 0,
                .data_region_handle = transfer,
                .data_offset = 0,
                .data_length = 128,
            };
            NevaServiceResult rd = sys_service_call(
                file.handle, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&req,
                0, transfer, sizeof(req), NEVA_DEADLINE_INFINITE);
            if (rd.status == NEVA_STATUS_OK && rd.value > 0) {
                size_t n = rd.value > 128 ? 128 : (size_t)rd.value;
                memcpy(hdr, mapping, n);
            }
            (void)sys_handle_close(transfer);
        }
        if (mapping != (void*)-1) (void)sys_shm_unmap(shm);
        else if (shm) (void)sys_handle_close(shm);
    }

    NevaServiceResult pager = sys_service_call(
        file.handle, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(file.handle);
    if (pager.status != NEVA_STATUS_OK || !pager.handle) return NEVA_INVALID_HANDLE;

    NevaServiceResult vmo = sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(pager.handle);
    return (vmo.status == NEVA_STATUS_OK && vmo.handle)
        ? vmo.handle : NEVA_INVALID_HANDLE;
}

static int build_argv_buf(char* const argv[], char* buf, size_t cap,
                          size_t* len_out, uint16_t* cnt_out) {
    size_t pos = 0;
    uint16_t cnt = 0;
    if (argv) {
        while (argv[cnt]) {
            size_t l = strlen(argv[cnt]) + 1U;
            if (pos + l > cap) return -E2BIG;
            memcpy(buf + pos, argv[cnt], l);
            pos += l;
            cnt++;
        }
    }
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

long silt_sys_execve(const char* pathname, char* const argv[],
                     char* const envp[]) {
    if (!pathname) return -EFAULT;
    char header[128];
    uint32_t vmo = resolve_exec_vmo(pathname, header);
    if (!vmo) return -ENOENT;

    if (header[0] == '#' && header[1] == '!') {
        size_t pos = 2;
        while (pos < 128 && (header[pos] == ' ' || header[pos] == '\t')) pos++;
        size_t start = pos;
        while (pos < 128 && header[pos] != '\n' && header[pos] != '\r'
               && header[pos] != ' ' && header[pos] != '\t' && header[pos] != '\0') {
            pos++;
        }
        if (pos == start) { (void)sys_handle_close(vmo); return -ENOEXEC; }
        char interp[128];
        memcpy(interp, header + start, pos - start);
        interp[pos - start] = '\0';
        (void)sys_handle_close(vmo);

        char* new_argv[64];
        size_t argc = 0;
        new_argv[argc++] = interp;
        new_argv[argc++] = (char*)(uintptr_t)pathname;
        if (argv) {
            for (size_t i = 1; argv[i] && argc + 1U < 64U; i++) {
                new_argv[argc++] = argv[i];
            }
        }
        new_argv[argc] = NULL;
        return silt_sys_execve(interp, new_argv, envp);
    }

    char interp_path[128];
    int has_interp = elf_find_interp(vmo, interp_path, sizeof(interp_path));
    if (has_interp < 0) { (void)sys_handle_close(vmo); return -ENOEXEC; }

    uint32_t exec_vmo = vmo;
    uint32_t dyn_app_vmo = 0;
    if (has_interp == 1) {
        uint32_t ldso_vmo = resolve_exec_vmo(interp_path, NULL);
        if (!ldso_vmo) { (void)sys_handle_close(vmo); return -ENOENT; }
        if (sys_handle_set_flags(vmo, 0) != NEVA_STATUS_OK) {
            (void)sys_handle_close(ldso_vmo);
            (void)sys_handle_close(vmo);
            return -ENOEXEC;
        }
        exec_vmo = ldso_vmo;
        dyn_app_vmo = vmo;
    }

    char argv_buf[4096];
    size_t argv_len = 0;
    uint16_t argv_cnt = 0;
    char* fallback_argv[2] = { (char*)(uintptr_t)pathname, NULL };
    int arc = build_argv_buf(argv ? argv : fallback_argv, argv_buf,
                             sizeof(argv_buf), &argv_len, &argv_cnt);
    if (arc < 0) {
        (void)sys_handle_close(exec_vmo);
        if (dyn_app_vmo) (void)sys_handle_close(dyn_app_vmo);
        return arc;
    }

    SiltExecInfoV3 info;
    memset(&info, 0, sizeof(info));
    info.magic = SILT_EXEC_INFO_MAGIC;
    info.version = SILT_EXEC_INFO_VERSION;
    info.total_size = sizeof(info);
    if (dyn_app_vmo) {
        info.dyn_flags = SILT_EXEC_DYN_FLAG_PRESENT;
        info.dyn_exec_vmo = dyn_app_vmo;
    }

    int rc = pack_envp(&info, envp);
    if (rc == 0) rc = silt_sys_fd_export(&info);
    if (rc < 0) {
        (void)sys_handle_close(exec_vmo);
        if (dyn_app_vmo) (void)sys_handle_close(dyn_app_vmo);
        return rc;
    }

    (void)sys_exec_image(exec_vmo, argv_buf, argv_len, argv_cnt, &info,
                         sizeof(info));
    (void)sys_handle_close(exec_vmo);
    if (dyn_app_vmo) (void)sys_handle_close(dyn_app_vmo);
    return -ENOEXEC;
}

static int encode_wait_status(const NevaWaitResult* res) {
    if (res->kind == WAIT_KIND_STOPPED) {
        return ((int)(res->exit_status & 0xFF) << 8) | 0x7F;
    }
    if (res->kind == WAIT_KIND_CONTINUED) return 0xFFFF;
    if (res->termination_signal != 0) {
        return silt_neva_to_linux_sig((int)(res->termination_signal & 0x7FU)) & 0x7F;
    }
    return ((int)(res->exit_status & 0xFF)) << 8;
}

long silt_sys_wait4(pid_t pid, int* wstatus, int options, void* rusage) {
    (void)rusage;
    if ((options & ~(WNOHANG | WUNTRACED | WCONTINUED)) != 0 || pid == 0 || pid < -1) {
        return -EINVAL;
    }
    uint64_t deadline = (options & WNOHANG) ? 0 : NEVA_DEADLINE_INFINITE;
    uint32_t flags = WAIT_REPORT_EXITED;
    if (options & WUNTRACED) flags |= WAIT_REPORT_STOPPED;
    if (options & WCONTINUED) flags |= WAIT_REPORT_CONTINUED;
    if (options & WNOHANG) flags |= WAIT_NOHANG;

    if (pid > 0) {
        int idx = child_find(pid);
        if (idx >= 0) {
            NevaWaitResult res = sys_wait_capability(
                g_children[idx].handle, flags, deadline);
            if (res.status == NEVA_STATUS_WOULD_BLOCK
                || res.status == NEVA_STATUS_TIMED_OUT) {
                return 0;
            }
            if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
            if (res.status != NEVA_STATUS_OK) return -ECHILD;
            if (wstatus) *wstatus = encode_wait_status(&res);
            if (res.kind == WAIT_KIND_EXITED) child_remove(idx);
            return (long)pid;
        }
        return -ECHILD;
    }

    int any_child = 0;
    for (uint32_t i = 0; i < SILT_CHILD_MAX; i++) {
        if (!g_children[i].in_use) continue;
        any_child = 1;
        NevaWaitResult res = sys_wait_capability(
            g_children[i].handle, flags | WAIT_NOHANG, 0);
        if (res.status == NEVA_STATUS_OK) {
            pid_t cpid = (pid_t)res.child_pid;
            if (wstatus) *wstatus = encode_wait_status(&res);
            if (res.kind == WAIT_KIND_EXITED) child_remove((int)i);
            return (long)cpid;
        }
        if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
    }
    if (!any_child) return -ECHILD;
    if (options & WNOHANG) return 0;

    NevaWaitResult res = sys_wait_raw(0, flags & ~WAIT_NOHANG, NEVA_DEADLINE_INFINITE);
    if (res.status == NEVA_STATUS_INTERRUPTED) return -EINTR;
    if (res.status != NEVA_STATUS_OK) return -ECHILD;
    if (wstatus) *wstatus = encode_wait_status(&res);
    if (res.kind == WAIT_KIND_EXITED) {
        int idx = child_find((pid_t)res.child_pid);
        if (idx >= 0) child_remove(idx);
    }
    return (long)res.child_pid;
}

int silt_linux_to_neva_sig(int sig) {
    switch (sig) {
        case SIGUSR1: return NEVA_NATIVE_SIGUSR1;
        case SIGUSR2: return NEVA_NATIVE_SIGUSR2;
        case SIGCHLD: return NEVA_NATIVE_SIGCHLD;
        case SIGCONT: return NEVA_NATIVE_SIGCONT;
        case SIGSTOP: return NEVA_NATIVE_SIGSTOP;
        case SIGTSTP: return NEVA_NATIVE_SIGTSTP;
        case SIGTTIN: return NEVA_NATIVE_SIGTTIN;
        case SIGTTOU: return NEVA_NATIVE_SIGTTOU;
        default: return sig;
    }
}

int silt_neva_to_linux_sig(int neva_sig) {
    switch (neva_sig) {
        case NEVA_NATIVE_SIGUSR1: return SIGUSR1;
        case NEVA_NATIVE_SIGUSR2: return SIGUSR2;
        case NEVA_NATIVE_SIGCHLD: return SIGCHLD;
        case NEVA_NATIVE_SIGCONT: return SIGCONT;
        case NEVA_NATIVE_SIGSTOP: return SIGSTOP;
        case NEVA_NATIVE_SIGTSTP: return SIGTSTP;
        case NEVA_NATIVE_SIGTTIN: return SIGTTIN;
        case NEVA_NATIVE_SIGTTOU: return SIGTTOU;
        default: return neva_sig;
    }
}

uint32_t silt_linux_to_neva_sigmask(uint64_t linux_mask) {
    uint32_t out = 0;
    for (int s = 1; s < 32; s++) {
        if ((linux_mask & (1ULL << (unsigned int)(s - 1))) != 0) {
            int ns = silt_linux_to_neva_sig(s);
            if (ns > 0 && ns < 32) out |= (1U << (unsigned int)ns);
        }
    }
    return out;
}

static uint64_t silt_neva_to_linux_sigmask(uint32_t neva_mask) {
    uint64_t out = 0;
    for (int ns = 1; ns < 32; ns++) {
        if ((neva_mask & (1U << (unsigned int)ns)) != 0) {
            int ls = silt_neva_to_linux_sig(ns);
            if (ls > 0 && ls < 64) out |= (1ULL << (unsigned int)(ls - 1));
        }
    }
    return out;
}

long silt_sys_kill(pid_t pid, int sig) {
    if (sig < 0 || sig >= 32) return -EINVAL;
    int neva_sig = silt_linux_to_neva_sig(sig);
    int idx = child_find(pid);
    if (idx >= 0 && g_children[idx].handle) {
        NevaStatus st = (NevaStatus)(int64_t)sys_rpc(
            g_children[idx].handle, PROCESS_RPC_SIGNAL, (uint64_t)neva_sig, 0);
        return st == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno(st);
    }
    int rc = sys_kill((uint32_t)pid, neva_sig);
    return rc == 0 ? 0 : -EPERM;
}

typedef struct {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
} SiltKSigaction;

long silt_sys_rt_sigaction(int sig, const void* act, void* oldact,
                           size_t sigsetsize) {
    if (sig <= 0 || sig >= 32 || sigsetsize < sizeof(uint64_t)) return -EINVAL;
    int neva_sig = silt_linux_to_neva_sig(sig);
    const SiltKSigaction* in = (const SiltKSigaction*)act;
    SiltKSigaction* out = (SiltKSigaction*)oldact;

    uint32_t new_mask = in ? silt_linux_to_neva_sigmask(in->mask) : 0;
    uint32_t old_mask = 0;
    sighandler_t new_h = in ? (sighandler_t)(uintptr_t)in->handler : (sighandler_t)0;
    sighandler_t prev = sys_signal_action(
        neva_sig, new_h, new_mask, in != NULL, out ? &old_mask : NULL);
    if (prev == (sighandler_t)(uintptr_t)-1) return -EINVAL;
    if (out) {
        out->handler = (void (*)(int))(uintptr_t)prev;
        out->flags = 0;
        out->restorer = NULL;
        out->mask = silt_neva_to_linux_sigmask(old_mask);
    }
    return 0;
}

long silt_sys_rt_sigprocmask(int how, const sigset_t* set, sigset_t* oldset,
                             size_t sigsetsize) {
    if (sigsetsize < sizeof(uint64_t)) return -EINVAL;
    size_t copy_bytes = sigsetsize < sizeof(g_user_sigmask)
        ? sigsetsize : sizeof(g_user_sigmask);
    if (oldset) memcpy(oldset, &g_user_sigmask, copy_bytes);

    if (set) {
        uint64_t incoming = 0;
        uint64_t cur = 0;
        memcpy(&incoming, set, sizeof(incoming));
        memcpy(&cur, &g_user_sigmask, sizeof(cur));
        if (how == 0 /* SIG_BLOCK */) cur |= incoming;
        else if (how == 1 /* SIG_UNBLOCK */) cur &= ~incoming;
        else if (how == 2 /* SIG_SETMASK */) cur = incoming;
        else return -EINVAL;
        memcpy(&g_user_sigmask, &cur, sizeof(cur));
    }

    uint64_t u_mask = 0;
    memcpy(&u_mask, &g_user_sigmask, sizeof(u_mask));
    uint32_t kernel_mask = silt_linux_to_neva_sigmask(
        u_mask & ~silt_sys_signalfd_watched_mask());
    (void)sys_signal_mask(2 /* SIG_SETMASK */, kernel_mask);
    return 0;
}

long silt_sys_rt_sigsuspend(const sigset_t* mask, size_t sigsetsize) {
    if (!mask || sigsetsize < sizeof(uint64_t)) return -EINVAL;
    uint64_t m = 0;
    memcpy(&m, mask, sizeof(m));
    (void)sys_signal_suspend(
        silt_linux_to_neva_sigmask(m & ~silt_sys_signalfd_watched_mask()));
    return -EINTR;
}

static uint32_t proc_handle_for(pid_t pid) {
    if (pid == 0 || pid == (pid_t)sys_getpid()) {
        NevaStartupHandleV1 rec;
        return neva_startup_find("process", &rec) == NEVA_STATUS_OK
            ? rec.handle : NEVA_INVALID_HANDLE;
    }
    int idx = child_find(pid);
    return idx >= 0 ? g_children[idx].handle : NEVA_INVALID_HANDLE;
}

long silt_sys_setpgid(pid_t pid, pid_t pgid) {
    if (pid < 0 || pgid < 0) return -EINVAL;
    uint32_t h = proc_handle_for(pid);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_SETPGID, (uint64_t)pgid, 0);
    return r == NEVA_STATUS_OK ? 0 : -silt_sys_status_errno((NevaStatus)r);
}

long silt_sys_getpgid(pid_t pid) {
    if (pid < 0) return -EINVAL;
    uint32_t h = proc_handle_for(pid);
    uint32_t selector = h ? 0U : (uint32_t)pid;
    if (!h && pid > 0) h = proc_handle_for(0);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_GETPGID, selector, 0);
    return r > 0 ? (long)r : -silt_sys_status_errno((NevaStatus)r);
}

long silt_sys_setsid(void) {
    uint32_t h = proc_handle_for(0);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_SETSID, 0, 0);
    return r > 0 ? (long)r : -silt_sys_status_errno((NevaStatus)r);
}

long silt_sys_getsid(pid_t pid) {
    if (pid < 0) return -EINVAL;
    uint32_t h = proc_handle_for(pid);
    uint32_t selector = h ? 0U : (uint32_t)pid;
    if (!h && pid > 0) h = proc_handle_for(0);
    if (!h) return -ESRCH;
    int64_t r = (int64_t)sys_rpc(h, PROCESS_RPC_GETSID, selector, 0);
    return r > 0 ? (long)r : -silt_sys_status_errno((NevaStatus)r);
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
    (void)size; (void)list;
    return -EPERM;
}

long silt_sys_setresuid(uid_t ruid, uid_t euid, uid_t suid) {
    (void)suid;
    if (ruid != (uid_t)-1 && ruid != neva_getuid()
        && neva_setuid(ruid) != NEVA_STATUS_OK) {
        return -EPERM;
    }
    if (euid != (uid_t)-1 && euid != neva_geteuid()
        && neva_seteuid(euid) != NEVA_STATUS_OK) {
        return -EPERM;
    }
    return 0;
}

long silt_sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid) {
    (void)sgid;
    if (rgid != (gid_t)-1 && rgid != neva_getgid()
        && neva_setgid(rgid) != NEVA_STATUS_OK) {
        return -EPERM;
    }
    if (egid != (gid_t)-1 && egid != neva_getegid()
        && neva_setegid(egid) != NEVA_STATUS_OK) {
        return -EPERM;
    }
    return 0;
}

long silt_sys_futex(volatile int* uaddr, int op, int val,
                    const struct timespec* ts) {
    (void)ts;
    int cmd = op & 0x7F;
    if (cmd == 0 /* FUTEX_WAIT */) {
        if (!uaddr) return -EFAULT;
        if (*uaddr != val) return -EAGAIN;
        return 0;
    }
    if (cmd == 1 /* FUTEX_WAKE */) return 0;
    return -ENOSYS;
}
