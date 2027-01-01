#include "silt_sys_internal.h"
#include "auth-helpers.h"
#include "neva_abi.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

static SiltSysLock g_syslog_lock;
static char g_syslog_ident[64];
static int g_syslog_opt;
static int g_syslog_facility = LOG_USER;
static int g_syslog_mask = 0xff;
static uint32_t g_syslog_kmsg_handle;
static int g_syslog_kmsg_probed;

void silt_sys_syslog_reset_locks_in_child(void) {
    silt_sys_lock_reset(&g_syslog_lock);
}

static uint32_t syslog_kmsg_handle(void) {
    silt_sys_lock(&g_syslog_lock);
    if (!g_syslog_kmsg_probed) {
        g_syslog_kmsg_probed = 1;
        NevaStartupHandleV1 rec;
        if (neva_startup_find("kmsg", &rec) == NEVA_STATUS_OK && rec.handle) {
            g_syslog_kmsg_handle = rec.handle;
        }
    }
    uint32_t h = g_syslog_kmsg_handle;
    silt_sys_unlock(&g_syslog_lock);
    return h;
}

static void silt_syslog_emit(int priority, const char* fmt, va_list ap) {
    int saved_errno = errno;
    if (!fmt) {
        errno = saved_errno;
        return;
    }

    char ident[64];
    int opt = 0;
    int fac = LOG_USER;
    int mask = 0xff;
    silt_sys_lock(&g_syslog_lock);
    mask = g_syslog_mask;
    opt = g_syslog_opt;
    fac = g_syslog_facility;
    memcpy(ident, g_syslog_ident, sizeof(ident));
    silt_sys_unlock(&g_syslog_lock);

    if ((mask & LOG_MASK(priority & 7)) == 0) {
        errno = saved_errno;
        return;
    }
    if ((priority & LOG_FACMASK) == 0) {
        priority |= fac;
    }

    struct timespec ts = { 0 };
    (void)silt_sys_clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t pid = (uint64_t)sys_getpid();
    const char* tag = ident[0] ? ident : "silt";

    char buf[1024];
    int hdr = snprintf(buf, sizeof(buf), "<%d>[%llu] %s[%llu]: ",
                       priority, (unsigned long long)ts.tv_sec,
                       tag, (unsigned long long)pid);
    if (hdr < 0) {
        errno = saved_errno;
        return;
    }
    size_t pos = (size_t)hdr >= sizeof(buf) - 1U ? (sizeof(buf) - 2U) : (size_t)hdr;
    errno = saved_errno;
    int body = vsnprintf(buf + pos, sizeof(buf) - pos - 1U, fmt, ap);
    if (body > 0) {
        size_t blen = (size_t)body;
        if (blen >= sizeof(buf) - pos - 1U) pos = sizeof(buf) - 2U;
        else pos += blen;
    }
    if (pos == 0U || buf[pos - 1U] != '\n') {
        buf[pos++] = '\n';
    }
    buf[pos] = '\0';

    int delivered = 0;
    uint32_t kmsg_h = syslog_kmsg_handle();
    if (kmsg_h) {
        if ((int64_t)sys_rpc(kmsg_h, FILE_RPC_WRITE,
                             (uint64_t)(uintptr_t)buf, pos) >= 0) {
            delivered = 1;
        }
    }
    if (!delivered) {
        long log_fd = silt_sys_openat(
            AT_FDCWD, "/var/log/syslog",
            O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0640);
        if (log_fd >= 0) {
            if (silt_sys_write((int)log_fd, buf, pos) > 0) {
                delivered = 1;
            }
            (void)silt_sys_close((int)log_fd);
        }
    }
    if (!delivered || (opt & LOG_PERROR) != 0) {
        (void)silt_sys_write(STDERR_FILENO, buf, pos);
    }
    errno = saved_errno;
}

__attribute__((visibility("default")))
void openlog(const char* ident, int opt, int facility) {
    silt_sys_lock(&g_syslog_lock);
    if (ident) {
        size_t n = strnlen(ident, sizeof(g_syslog_ident) - 1U);
        memcpy(g_syslog_ident, ident, n);
        g_syslog_ident[n] = '\0';
    } else {
        g_syslog_ident[0] = '\0';
    }
    g_syslog_opt = opt;
    g_syslog_facility = facility ? facility : LOG_USER;
    silt_sys_unlock(&g_syslog_lock);
}

__attribute__((visibility("default")))
void closelog(void) {
    silt_sys_lock(&g_syslog_lock);
    g_syslog_ident[0] = '\0';
    g_syslog_opt = 0;
    g_syslog_facility = LOG_USER;
    silt_sys_unlock(&g_syslog_lock);
}

__attribute__((visibility("default")))
int setlogmask(int maskpri) {
    silt_sys_lock(&g_syslog_lock);
    int prev = g_syslog_mask;
    if (maskpri != 0) g_syslog_mask = maskpri;
    silt_sys_unlock(&g_syslog_lock);
    return prev;
}

__attribute__((visibility("default")))
void vsyslog(int priority, const char* fmt, va_list ap) {
    silt_syslog_emit(priority, fmt, ap);
}

__attribute__((visibility("default")))
void syslog(int priority, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    silt_syslog_emit(priority, fmt, ap);
    va_end(ap);
}

__attribute__((visibility("default")))
void vsyslog_r(int priority, void* data, const char* fmt, va_list ap) {
    (void)data;
    silt_syslog_emit(priority, fmt, ap);
}

__attribute__((visibility("default")))
void syslog_r(int priority, void* data, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsyslog_r(priority, data, fmt, ap);
    va_end(ap);
}

#define AUTH_LOGIN 1U
#define AUTH_SWITCH_USER 3U

static int find_auth_service(NevaStartupHandleV1* record) {
    if (neva_startup_find("auth", record) == NEVA_STATUS_OK) return 0;
    if (neva_startup_find("auth.login", record) == NEVA_STATUS_OK) return 0;
    return -1;
}

__attribute__((visibility("default")))
int silt_auth_verify_password(const char* username, const char* password,
                              uint32_t* token_out) {
    if (token_out) *token_out = NEVA_INVALID_HANDLE;

    NevaStartupHandleV1 record;
    if (find_auth_service(&record) < 0) {
        errno = EACCES;
        return -1;
    }

    char payload[160];
    size_t payload_len = 0;
    if (silt_auth_build_request(username, password, payload, sizeof(payload),
                                &payload_len) < 0) {
        silt_auth_secure_wipe(payload, sizeof(payload));
        errno = EINVAL;
        return -1;
    }

    NevaServiceResult resolved = sys_service_call(
        record.handle, SERVICE_ACTIVATION_RPC_RESOLVE, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) {
        silt_auth_secure_wipe(payload, sizeof(payload));
        errno = EACCES;
        return -1;
    }

    uint32_t token = NEVA_INVALID_HANDLE;
    uint64_t rc = sys_ipc_call_buf_handle(
        resolved.handle, AUTH_LOGIN, payload, (uint32_t)payload_len, 0, 0, &token);
    silt_auth_secure_wipe(payload, sizeof(payload));
    (void)sys_handle_close(resolved.handle);

    if (rc != 0 || token == NEVA_INVALID_HANDLE) {
        if (token != NEVA_INVALID_HANDLE) (void)sys_handle_close(token);
        errno = EACCES;
        return -1;
    }

    if (token_out) *token_out = token;
    else (void)sys_handle_close(token);
    return 0;
}

__attribute__((visibility("default")))
int silt_auth_switch_user(const char* username, uint32_t* token_out) {
    if (token_out) *token_out = NEVA_INVALID_HANDLE;
    if (!username || username[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    size_t len = 0;
    while (username[len] != '\0') {
        if (username[len] == ':' || username[len] == '\n' || len >= 31U) {
            errno = EINVAL;
            return -1;
        }
        len++;
    }
    NevaStartupHandleV1 record;
    if (find_auth_service(&record) < 0) {
        errno = EACCES;
        return -1;
    }
    NevaServiceResult res = sys_service_call(
        record.handle, AUTH_SWITCH_USER, (uint64_t)(uintptr_t)username, 0, 0,
        (uint32_t)(len + 1U), NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK || res.handle == NEVA_INVALID_HANDLE) {
        if (res.handle != NEVA_INVALID_HANDLE) (void)sys_handle_close(res.handle);
        errno = res.status == NEVA_STATUS_NOT_FOUND ? ENOENT : EPERM;
        return -1;
    }
    if (token_out) *token_out = res.handle;
    else (void)sys_handle_close(res.handle);
    return 0;
}

__attribute__((visibility("default")))
int silt_credential_apply(uint32_t token) {
    if (token == NEVA_INVALID_HANDLE) {
        errno = EINVAL;
        return -1;
    }
    if (sys_credential_apply(token) != 0) {
        (void)sys_handle_close(token);
        errno = EPERM;
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
int silt_credential_close(uint32_t token) {
    if (token == NEVA_INVALID_HANDLE) {
        errno = EINVAL;
        return -1;
    }
    if (sys_handle_close(token) != NEVA_STATUS_OK) {
        errno = EBADF;
        return -1;
    }
    return 0;
}

__attribute__((visibility("default")))
void int_to_str_buf(uint64_t val, char* buf, int bufsize) {
    if (!buf || bufsize < 2) return;
    if (val == 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return;
    }
    char tmp[20];
    int pos = 0;
    while (val > 0 && pos < 20) {
        tmp[pos++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    int out = 0;
    while (pos > 0 && out + 1 < bufsize) {
        buf[out++] = tmp[--pos];
    }
    buf[out] = '\0';
}

__attribute__((visibility("default")))
SiltCleanup* g_silt_cleanup_head;
#if defined(__mips__)
// MIPS32 user_mips32.ld has no PT_TLS segment; keep cleanup stack in regular
// BSS so static links do not fail on STT_TLS symbols.
static SiltCleanup* t_silt_cleanup_head;
#else
static _Thread_local SiltCleanup* t_silt_cleanup_head;
#endif

static inline void silt_cleanup_sync_legacy_global(SiltCleanup* head) {
    // Keep the legacy exported symbol mirrored for single-threaded callers
    // (e.g. setjmp_silt.S and check-cleanup) without racing across threads.
    if (__builtin_expect(!silt_sys_is_multithreaded(), 1)) {
        g_silt_cleanup_head = head;
    }
}

__attribute__((visibility("default")))
uint32_t silt_cleanup_begin(SiltCleanup* cleanup) {
    uint32_t mask = (uint32_t)silt_neva_signal_mask(0, UINT32_MAX);
    *cleanup = (SiltCleanup){ .previous = t_silt_cleanup_head };
    t_silt_cleanup_head = cleanup;
    silt_cleanup_sync_legacy_global(cleanup);
    return mask;
}

__attribute__((visibility("default")))
uint32_t silt_cleanup_adopt(SiltCleanup* cleanup, uint32_t handle) {
    if (t_silt_cleanup_head != cleanup || cleanup->handle) sys_exit(127);
    if (handle && sys_handle_set_flags(handle, HANDLE_FLAG_CLOEXEC) != NEVA_STATUS_OK) {
        (void)sys_handle_close(handle);
        handle = 0;
    }
    cleanup->handle = handle;
    return handle;
}

__attribute__((visibility("default")))
void silt_cleanup_ready(uint32_t mask) {
    // Preserve blocked real-time signal bits 32..63 while restoring legacy
    // 32-bit cleanup masks.
    uint64_t hi = silt_neva_signal_mask(3, 0) & ~0xFFFFFFFFULL;
    (void)silt_neva_signal_mask(2, hi | (uint64_t)mask);
}

static void silt_cleanup_pop(void) {
    SiltCleanup* cleanup = t_silt_cleanup_head;
    t_silt_cleanup_head = cleanup->previous;
    silt_cleanup_sync_legacy_global(t_silt_cleanup_head);
    uint32_t handle = cleanup->handle;
    cleanup->handle = 0;
    if (handle) (void)sys_handle_close(handle);
}

__attribute__((visibility("default")))
void silt_cleanup_end(SiltCleanup* cleanup) {
    uint64_t mask = silt_neva_signal_mask(0, ~0ULL);
    if (t_silt_cleanup_head != cleanup) sys_exit(127);
    silt_cleanup_pop();
    (void)silt_neva_signal_mask(2, mask);
}

__attribute__((visibility("default")))
void silt_cleanup_unwind(SiltCleanup* checkpoint) {
    uint64_t mask = silt_neva_signal_mask(0, ~0ULL);
    SiltCleanup* cursor = t_silt_cleanup_head;
    while (cursor && cursor != checkpoint) cursor = cursor->previous;
    if (cursor != checkpoint) {
        if (!silt_sys_is_multithreaded()) sys_exit(127);
        // When multithreaded, legacy setjmp_silt.S snapshots g_silt_cleanup_head
        // rather than this thread's TLS head; unwind only this thread's guards.
        checkpoint = NULL;
    }
    while (t_silt_cleanup_head != checkpoint) silt_cleanup_pop();
    (void)silt_neva_signal_mask(2, mask);
}

__attribute__((visibility("default")))
void silt_sys_signal_unwind(uintptr_t target_sp) {
    (void)neva_arch_syscall1(SYS_SIGNAL_UNWIND, target_sp);
}

SiltSysLock g_silt_fd_lock;

__attribute__((noinline, cold))
NevaServiceResult silt_sys_service_call_retry(
        uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
        uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline,
        NevaServiceResult first) {
    // Only yield briefly for transient kernel port-queue bursts; never burn
    // 100+ ms sleeping on permanent resource quota errors (SILT-C11).
    NevaServiceResult res = first;
    for (uint32_t attempt = 0; attempt < 8U; attempt++) {
        sys_yield();
        res = sys_service_call(
            remote, method, arg0, arg1, transfer_handle,
            payload_length, deadline);
        if (res.status != NEVA_STATUS_LIMIT_REACHED) return res;
    }
    return res;
}

void silt_sys_lock(SiltSysLock* lock) {
    uint32_t expected = 0U;
    if (__builtin_expect(__atomic_compare_exchange_n(
            &lock->state, &expected, 1U, 0,
            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED), 1)) {
        return;
    }
    for (unsigned spin = 0; spin < 24U; spin++) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
        if (__atomic_load_n(&lock->state, __ATOMIC_RELAXED) == 0U) {
            uint32_t zero = 0U;
            if (__atomic_compare_exchange_n(&lock->state, &zero, 1U, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return;
            }
        }
    }
    for (;;) {
        uint32_t cur = __atomic_load_n(&lock->state, __ATOMIC_RELAXED);
        if (cur == 0U) {
            uint32_t zero = 0U;
            if (__atomic_compare_exchange_n(&lock->state, &zero, 2U, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return;
            }
            continue;
        }
        if (cur == 1U) {
            uint32_t one = 1U;
            if (!__atomic_compare_exchange_n(&lock->state, &one, 2U, 0,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                continue;
            }
        }
        (void)sys_futex((uintptr_t)&lock->state,
                        NEVA_FUTEX_WAIT | NEVA_FUTEX_PRIVATE,
                        2U, NEVA_DEADLINE_INFINITE, 0, 0);
    }
}

void silt_sys_unlock(SiltSysLock* lock) {
    if (__atomic_exchange_n(&lock->state, 0U, __ATOMIC_RELEASE) == 2U) {
        (void)sys_futex((uintptr_t)&lock->state,
                        NEVA_FUTEX_WAKE | NEVA_FUTEX_PRIVATE,
                        1U, 0, 0, 0);
    }
}

void silt_sys_lock_reset(SiltSysLock* lock) {
    __atomic_store_n(&lock->state, 0U, __ATOMIC_RELAXED);
}
