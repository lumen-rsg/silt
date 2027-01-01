#include "silt_sys_internal.h"

#include "libc.h"
#include "lock.h"
#include "pthread_impl.h"

#include <elf.h>
#include <sched.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

_Static_assert(sizeof(struct pthread) <= 1024U,
               "struct pthread exceeds LDSO_TLS_HEADROOM (1024 bytes)");

extern int _dl_tls_info(uintptr_t* tp_out, size_t* headroom_out);
extern int _dl_tls_layout(size_t* above_tp_out, size_t* align_out,
                          size_t* count_out);
extern int _dl_tls_get_module(size_t index, void** image_out,
                              size_t* filesz_out, size_t* memsz_out,
                              size_t* align_out, size_t* offset_out);
extern void _dl_tls_destroy_thread(uintptr_t tp);
extern void _dl_run_init_arrays(void);
extern const uintptr_t* _dl_get_auxv(void) __attribute__((__weak__));
extern void __init_libc(char** envp, char* pn);
extern hidden long __cancel(void) __attribute__((__weak__));

static uintptr_t g_static_dtv[65] = { 1, 0 };
static struct tls_module g_silt_tls_mods[64];
static uintptr_t g_silt_main_tp = 0;
static size_t g_silt_tls_synced_cnt = (size_t)-1;
static size_t g_silt_tls_synced_above_tp = 0;
static size_t g_silt_tls_synced_align = 0;
static pthread_rwlock_t g_silt_ptc_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t g_silt_tls_sync_lock = PTHREAD_MUTEX_INITIALIZER;

int silt_sys_is_multithreaded(void) {
    return libc.threads_minus_1 != 0;
}

static void silt_sync_tls_layout(void) {
    size_t above_tp = GAP_ABOVE_TP;
    size_t tls_align = 16U;
    size_t mod_cnt = 0U;
    int has_layout = (_dl_tls_layout(&above_tp, &tls_align, &mod_cnt) == 0);
    size_t eff_cnt = (has_layout && mod_cnt > 0U)
        ? (mod_cnt > 64U ? 64U : mod_cnt) : 0U;
    if (tls_align < 16U) tls_align = 16U;
    if (__atomic_load_n(&g_silt_tls_synced_cnt, __ATOMIC_ACQUIRE) == eff_cnt
        && g_silt_tls_synced_above_tp == above_tp
        && g_silt_tls_synced_align == tls_align) {
        return;
    }
    if (eff_cnt > 0U) {
        struct tls_module* head = NULL;
        struct tls_module* tail = NULL;
        size_t loaded = 0U;
        for (size_t i = 0; i < eff_cnt; i++) {
            void* image = NULL;
            size_t filesz = 0, memsz = 0, align = 16, offset = 0;
            if (_dl_tls_get_module(i, &image, &filesz, &memsz, &align, &offset) != 0) {
                break;
            }
            struct tls_module* m = &g_silt_tls_mods[i];
            memset(m, 0, sizeof(*m));
            m->image = image;
            m->len = filesz;
            m->size = memsz;
            m->align = align;
            m->offset = offset;
            if (!head) head = m;
            else tail->next = m;
            tail = m;
            loaded++;
        }
        libc.tls_head = head;
        libc.tls_cnt = loaded;
    } else {
        libc.tls_head = NULL;
        libc.tls_cnt = 0;
    }

    uintptr_t tp = g_silt_main_tp;
    g_static_dtv[0] = libc.tls_cnt ? libc.tls_cnt : 1;
    if (libc.tls_cnt > 0U) {
        for (size_t i = 0; i < libc.tls_cnt && i < 64U; i++) {
            g_static_dtv[i + 1U] = tp + g_silt_tls_mods[i].offset;
        }
    } else {
        g_static_dtv[1] = tp + GAP_ABOVE_TP;
    }

    size_t raw_need = sizeof(struct pthread) + above_tp + tls_align
        + (libc.tls_cnt + 1U) * sizeof(uintptr_t);
    libc.tls_align = tls_align;
    libc.tls_size = (raw_need + 15U) & ~(size_t)15U;
    g_silt_tls_synced_above_tp = above_tp;
    g_silt_tls_synced_align = tls_align;
    __atomic_store_n(&g_silt_tls_synced_cnt, eff_cnt, __ATOMIC_RELEASE);
}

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
        if (page < 0 || (uintptr_t)page < USER_MMAP_BASE) a_crash();
        tp = (uintptr_t)page + 1024U;
#ifdef TP_OFFSET
        __set_thread_area((void*)(tp + TP_OFFSET));
#else
        __set_thread_area((void*)tp);
#endif
    }

    struct pthread* td = (struct pthread*)(tp - sizeof(struct pthread));
    memset(td, 0, sizeof(*td));
    td->self = td;
    td->prev = td->next = td;
    td->tid = (int)sys_set_tid_address((uintptr_t)&__thread_list_lock);
    td->detach_state = DT_JOINABLE;
    td->locale = &libc.global_locale;
    td->robust_list.head = &td->robust_list.head;
    if (aux && aux[AT_RANDOM]) {
        uintptr_t canary = 0;
        memcpy(&canary, (const void*)aux[AT_RANDOM], sizeof(canary));
        td->canary = canary;
    }

    g_silt_main_tp = tp;
    silt_sync_tls_layout();
    td->dtv = g_static_dtv;
    libc.can_do_threads = 1;
}

hidden void __inhibit_ptc(void) {
    pthread_rwlock_wrlock(&g_silt_ptc_rwlock);
}

hidden void __acquire_ptc(void) {
    pthread_rwlock_rdlock(&g_silt_ptc_rwlock);
    size_t above_tp = GAP_ABOVE_TP;
    size_t tls_align = 16U;
    size_t mod_cnt = 0U;
    int has_layout = (_dl_tls_layout(&above_tp, &tls_align, &mod_cnt) == 0);
    size_t eff_cnt = (has_layout && mod_cnt > 0U)
        ? (mod_cnt > 64U ? 64U : mod_cnt) : 0U;
    if (tls_align < 16U) tls_align = 16U;
    if (__builtin_expect(
            __atomic_load_n(&g_silt_tls_synced_cnt, __ATOMIC_ACQUIRE) != eff_cnt
            || g_silt_tls_synced_above_tp != above_tp
            || g_silt_tls_synced_align != tls_align, 0)) {
        pthread_mutex_lock(&g_silt_tls_sync_lock);
        silt_sync_tls_layout();
        pthread_mutex_unlock(&g_silt_tls_sync_lock);
    }
}

hidden void __release_ptc(void) {
    pthread_rwlock_unlock(&g_silt_ptc_rwlock);
}

typedef struct {
    int (*func)(void*);
    void* arg;
} SiltThreadStart;

static void __attribute__((noreturn)) silt_thread_start(void* p) {
    const SiltThreadStart st = *(const SiltThreadStart*)p;
    int rc = st.func(st.arg);
    _dl_tls_destroy_thread(0);
    sys_thread_exit(rc, 0, 0);
}

hidden int __clone(int (*func)(void*), void* stack, int flags, void* arg, ...) {
    if (!func) return -EINVAL;
    if ((flags & CLONE_THREAD) == 0) {
        long pid = silt_sys_clone((unsigned long)flags, stack, NULL, NULL, NULL);
        if (pid == 0) {
            int rc = func(arg);
            _Exit(rc);
        }
        return (int)pid;
    }
    if (!stack) return -EINVAL;
    va_list ap;
    va_start(ap, arg);
    int* ptid = va_arg(ap, int*);
    void* tls = va_arg(ap, void*);
    int* ctid = va_arg(ap, int*);
    va_end(ap);

    uintptr_t sp = ((uintptr_t)stack & ~(uintptr_t)15U) - sizeof(SiltThreadStart);
    SiltThreadStart* start = (SiltThreadStart*)sp;
    start->func = func;
    start->arg = arg;

    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .flags = 0,
        .entry = (uintptr_t)silt_thread_start,
        .stack = sp,
        .arg = sp,
        .tls_base = (flags & CLONE_SETTLS) ? (uintptr_t)tls : 0,
        .parent_tid_va = (flags & CLONE_PARENT_SETTID) ? (uintptr_t)ptid : 0,
        .clear_tid_va = (flags & CLONE_CHILD_CLEARTID) ? (uintptr_t)ctid : 0,
    };
    int64_t tid = sys_thread_create(&req);
    if (tid > 0) return (int)tid;
    if (tid == NEVA_STATUS_LIMIT_REACHED) return -EAGAIN;
    if (tid == NEVA_STATUS_NO_MEMORY) return -ENOMEM;
    if (tid == NEVA_STATUS_FAULT) return -EFAULT;
    return -EINVAL;
}

hidden void __attribute__((noreturn)) __unmapself(void* base, size_t size) {
    _dl_tls_destroy_thread(0);
    sys_thread_exit(0, (uintptr_t)base, size);
}

// Non-svc replacements for the 4 excluded musl AArch64 assembly files.
hidden const char __cp_begin[1] = { 0 };
hidden const char __cp_end[1] = { 0 };
hidden const char __cp_cancel[1] = { 0 };

hidden long __syscall_cp_asm(volatile void* cancel, long nr,
                             long u, long v, long w, long x, long y, long z) {
    if (cancel && *(const volatile int*)cancel) {
        return __cancel ? __cancel() : -ECANCELED;
    }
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
    static uintptr_t envp_and_auxv[65 + 64];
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
    uintptr_t secure = (uid != euid || gid != egid) ? 1U : 0U;
#ifdef SILT_EXEC_DYN_FLAG_SECURE
    {
        const SiltExecInfoV3* einfo = (const SiltExecInfoV3*)exec_info_addr;
        if (silt_exec_info_v3_valid(einfo)
            && (einfo->dyn_flags & SILT_EXEC_DYN_FLAG_SECURE) != 0U) {
            secure = 1U;
        }
    }
#endif

    const uintptr_t* dl_auxv = _dl_get_auxv ? _dl_get_auxv() : NULL;
    int has_pagesz = 0, has_random = 0, has_uid = 0, has_euid = 0;
    int has_gid = 0, has_egid = 0, has_secure = 0;
    if (dl_auxv) {
        size_t cap = sizeof(envp_and_auxv) / sizeof(envp_and_auxv[0]);
        size_t max_pairs = (cap > idx + 16U) ? ((cap - idx - 16U) / 2U) : 0U;
        for (size_t p = 0; p < max_pairs && dl_auxv[p * 2U] != AT_NULL; p++) {
            uintptr_t tag = dl_auxv[p * 2U];
            uintptr_t val = dl_auxv[p * 2U + 1U];
            if (tag == AT_PAGESZ) {
                has_pagesz = 1;
                if (!val) val = USER_PAGE_SIZE;
            } else if (tag == AT_RANDOM) {
                has_random = 1;
                if (!val) val = (uintptr_t)rand_bytes;
            } else if (tag == AT_UID) {
                has_uid = 1;
            } else if (tag == AT_EUID) {
                has_euid = 1;
            } else if (tag == AT_GID) {
                has_gid = 1;
            } else if (tag == AT_EGID) {
                has_egid = 1;
            } else if (tag == AT_SECURE) {
                has_secure = 1;
                val |= secure;
            }
            envp_and_auxv[idx++] = tag;
            envp_and_auxv[idx++] = val;
        }
    }
    if (!has_pagesz) { envp_and_auxv[idx++] = AT_PAGESZ; envp_and_auxv[idx++] = USER_PAGE_SIZE; }
    if (!has_random) { envp_and_auxv[idx++] = AT_RANDOM; envp_and_auxv[idx++] = (uintptr_t)rand_bytes; }
    if (!has_uid)    { envp_and_auxv[idx++] = AT_UID;    envp_and_auxv[idx++] = uid; }
    if (!has_euid)   { envp_and_auxv[idx++] = AT_EUID;   envp_and_auxv[idx++] = euid; }
    if (!has_gid)    { envp_and_auxv[idx++] = AT_GID;    envp_and_auxv[idx++] = gid; }
    if (!has_egid)   { envp_and_auxv[idx++] = AT_EGID;   envp_and_auxv[idx++] = egid; }
    if (!has_secure) { envp_and_auxv[idx++] = AT_SECURE; envp_and_auxv[idx++] = secure; }
    envp_and_auxv[idx++] = AT_NULL; envp_and_auxv[idx++] = 0;

    char* prog = (argc > 0 && argv && argv[0]) ? argv[0] : (char*)"";
    __init_libc((char**)envp_and_auxv, prog);
    __default_stacksize = 2U * 1024U * 1024U;
    silt_sys_init_self_exe(prog);
    {
        volatile uintptr_t stack_probe = (uintptr_t)&stack_probe;
        uintptr_t stack_top = (stack_probe + USER_PAGE_SIZE - 1U)
            & ~(uintptr_t)(USER_PAGE_SIZE - 1U);
        struct pthread* self = __pthread_self();
        if (self && !self->stack) {
            self->stack = (void*)stack_top;
            self->stack_size = 4U * 1024U * 1024U;
        }
    }
    _dl_run_init_arrays();
    if (envp_out) *envp_out = (char**)envp_and_auxv;
}

typedef struct {
    size_t size;
    size_t align;
    union {
        size_t offset;
        void* ptr;
    } loc;
    void* templ;
} SiltEmutlsObject;

typedef struct {
    size_t size;
    void** data;
} SiltEmutlsArray;

static pthread_mutex_t g_emutls_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_emutls_once = PTHREAD_ONCE_INIT;
static int g_emutls_ready = 0;
static pthread_key_t g_emutls_key;
static size_t g_emutls_next_offset = 0;

static void emutls_destroy(void* ptr) {
    SiltEmutlsArray* arr = (SiltEmutlsArray*)ptr;
    if (!arr) return;
    for (size_t i = 0; i < arr->size; i++) {
        free(arr->data[i]);
    }
    free(arr->data);
    free(arr);
}

static void emutls_init_key(void) {
    (void)pthread_key_create(&g_emutls_key, emutls_destroy);
    __atomic_store_n(&g_emutls_ready, 1, __ATOMIC_RELEASE);
}

__attribute__((visibility("default")))
void* __emutls_get_address(SiltEmutlsObject* obj) {
    if (__builtin_expect(!__atomic_load_n(&g_emutls_ready, __ATOMIC_ACQUIRE), 0)) {
        (void)pthread_once(&g_emutls_once, emutls_init_key);
    }

    size_t offset = __atomic_load_n(&obj->loc.offset, __ATOMIC_ACQUIRE);
    if (offset == 0) {
        pthread_mutex_lock(&g_emutls_lock);
        offset = obj->loc.offset;
        if (offset == 0) {
            offset = ++g_emutls_next_offset;
            __atomic_store_n(&obj->loc.offset, offset, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&g_emutls_lock);
    }

    SiltEmutlsArray* arr = (SiltEmutlsArray*)pthread_getspecific(g_emutls_key);
    if (!arr) {
        arr = (SiltEmutlsArray*)calloc(1, sizeof(*arr));
        if (!arr) a_crash();
        if (pthread_setspecific(g_emutls_key, arr) != 0) a_crash();
    }

    if (offset > arr->size) {
        size_t new_size = arr->size ? arr->size * 2U : 16U;
        while (new_size < offset) new_size *= 2U;
        void** new_data = (void**)realloc(arr->data, new_size * sizeof(void*));
        if (!new_data) a_crash();
        memset(new_data + arr->size, 0,
               (new_size - arr->size) * sizeof(void*));
        arr->data = new_data;
        arr->size = new_size;
    }

    void* ret = arr->data[offset - 1U];
    if (!ret) {
        size_t align = obj->align < sizeof(void*) ? sizeof(void*) : obj->align;
        size_t sz = obj->size ? obj->size : 1U;
        if (posix_memalign(&ret, align, sz) != 0 || !ret) a_crash();
        if (obj->templ) memcpy(ret, obj->templ, obj->size);
        else memset(ret, 0, obj->size);
        arr->data[offset - 1U] = ret;
    }
    return ret;
}

__attribute__((visibility("default")))
void __emutls_register_common(SiltEmutlsObject* obj, size_t size,
                              size_t align, void* templ) {
    if (obj->size < size) {
        obj->size = size;
        obj->templ = templ;
    }
    if (obj->align < align) obj->align = align;
}
