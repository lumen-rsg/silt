#include "silt_sys_internal.h"

#include "libc.h"
#include "pthread_impl.h"

#include <elf.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

_Static_assert(sizeof(struct pthread) <= 1024U,
               "struct pthread exceeds LDSO_TLS_HEADROOM (1024 bytes)");

extern int _dl_tls_info(uintptr_t* tp_out, size_t* headroom_out);
extern void __init_libc(char** envp, char* pn);

static uintptr_t g_static_dtv[2] = { 1, 0 };

// Override musl's weak __init_tls so we preserve ld-silt.so.1's tpidr_el0 and
// initialize musl's struct pthread inside the 1024-byte headroom below TP.
void __init_tls(size_t* aux) {
    uintptr_t tp = 0;
    size_t headroom = 0;
    if (_dl_tls_info(&tp, &headroom) != 0 || tp == 0 || headroom < sizeof(struct pthread)) {
        int64_t page = sys_mmap_raw(
            NULL, USER_PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE,
            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_INHERIT,
            NEVA_INVALID_HANDLE, 0);
        if (page < (int64_t)USER_MMAP_BASE) a_crash();
        tp = (uintptr_t)page + 1024U;
        __set_thread_area((void*)tp);
    }

    struct pthread* td = (struct pthread*)(tp - sizeof(struct pthread));
    memset(td, 0, sizeof(*td));
    td->self = td;
    td->prev = td->next = td;
    td->tid = (int)sys_getpid();
    td->detach_state = DT_JOINABLE;
    td->locale = &libc.global_locale;
    td->robust_list.head = &td->robust_list.head;
    if (aux && aux[AT_RANDOM]) {
        uintptr_t canary = 0;
        memcpy(&canary, (const void*)aux[AT_RANDOM], sizeof(canary));
        td->canary = canary;
    }
    g_static_dtv[0] = 1;
    g_static_dtv[1] = tp + GAP_ABOVE_TP;
    td->dtv = g_static_dtv;

    libc.can_do_threads = 1;
    libc.tls_align = 16;
    libc.tls_size = sizeof(struct pthread) + GAP_ABOVE_TP;
}

// Non-svc replacements for the 4 excluded musl AArch64 assembly files.
hidden const char __cp_begin[1] = { 0 };
hidden const char __cp_end[1] = { 0 };
hidden const char __cp_cancel[1] = { 0 };

hidden long __syscall_cp_asm(volatile void* cancel, long nr,
                             long u, long v, long w, long x, long y, long z) {
    if (cancel && *(const volatile int*)cancel) return -ECANCELED;
    return __silt_syscall(nr, u, v, w, x, y, z);
}

hidden void __restore(void) {
    (void)neva_arch_syscall0(SYS_SIGRETURN);
}

hidden void __restore_rt(void) {
    (void)neva_arch_syscall0(SYS_SIGRETURN);
}

__attribute__((visibility("default")))
void __silt_musl_init_runtime(int argc, char* argv[], uintptr_t exec_info_addr,
                              char*** envp_out) {
    char** envp = NULL;
    size_t envc = 0;
    silt_sys_startup_init(exec_info_addr, &envp, &envc);

    // Build contiguous [envp[0..envc-1], NULL, auxv...] for __init_libc().
    static uintptr_t envp_and_auxv[65 + 24];
    size_t idx = 0;
    for (size_t i = 0; i < envc && i < 64U; i++) {
        envp_and_auxv[idx++] = (uintptr_t)envp[i];
    }
    envp_and_auxv[idx++] = 0;

    static uint8_t rand_bytes[16];
    (void)silt_sys_getrandom(rand_bytes, sizeof(rand_bytes), 0);

    uintptr_t uid = neva_getuid();
    uintptr_t euid = neva_geteuid();
    uintptr_t gid = neva_getgid();
    uintptr_t egid = neva_getegid();

    envp_and_auxv[idx++] = AT_PAGESZ;  envp_and_auxv[idx++] = USER_PAGE_SIZE;
    envp_and_auxv[idx++] = AT_RANDOM;  envp_and_auxv[idx++] = (uintptr_t)rand_bytes;
    envp_and_auxv[idx++] = AT_UID;     envp_and_auxv[idx++] = uid;
    envp_and_auxv[idx++] = AT_EUID;    envp_and_auxv[idx++] = euid;
    envp_and_auxv[idx++] = AT_GID;     envp_and_auxv[idx++] = gid;
    envp_and_auxv[idx++] = AT_EGID;    envp_and_auxv[idx++] = egid;
    envp_and_auxv[idx++] = AT_SECURE;  envp_and_auxv[idx++] = 0;
    envp_and_auxv[idx++] = AT_NULL;    envp_and_auxv[idx++] = 0;

    char* prog = (argc > 0 && argv && argv[0]) ? argv[0] : (char*)"";
    __init_libc((char**)envp_and_auxv, prog);
    if (envp_out) *envp_out = (char**)envp_and_auxv;
}
