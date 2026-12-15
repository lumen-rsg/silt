#include "silt_sys_internal.h"
#include "auth-helpers.h"
#include "neva_abi.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>

__attribute__((visibility("default")))
void vsyslog_r(int priority, void* data, const char* fmt, va_list ap) {
    (void)priority;
    (void)data;
    (void)fmt;
    (void)ap;
}

__attribute__((visibility("default")))
void syslog_r(int priority, void* data, const char* fmt, ...) {
    (void)priority;
    (void)data;
    (void)fmt;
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

__attribute__((visibility("default")))
uint32_t silt_cleanup_begin(SiltCleanup* cleanup) {
    uint32_t mask = (uint32_t)sys_signal_mask(0, UINT32_MAX);
    *cleanup = (SiltCleanup){ .previous = g_silt_cleanup_head };
    g_silt_cleanup_head = cleanup;
    return mask;
}

__attribute__((visibility("default")))
uint32_t silt_cleanup_adopt(SiltCleanup* cleanup, uint32_t handle) {
    if (g_silt_cleanup_head != cleanup || cleanup->handle) sys_exit(127);
    if (handle && sys_handle_set_flags(handle, HANDLE_FLAG_CLOEXEC) != NEVA_STATUS_OK) {
        (void)sys_handle_close(handle);
        handle = 0;
    }
    cleanup->handle = handle;
    return handle;
}

__attribute__((visibility("default")))
void silt_cleanup_ready(uint32_t mask) {
    (void)sys_signal_mask(2, mask);
}

static void silt_cleanup_pop(void) {
    SiltCleanup* cleanup = g_silt_cleanup_head;
    g_silt_cleanup_head = cleanup->previous;
    uint32_t handle = cleanup->handle;
    cleanup->handle = 0;
    if (handle) (void)sys_handle_close(handle);
}

__attribute__((visibility("default")))
void silt_cleanup_end(SiltCleanup* cleanup) {
    uint32_t mask = (uint32_t)sys_signal_mask(0, UINT32_MAX);
    if (g_silt_cleanup_head != cleanup) sys_exit(127);
    silt_cleanup_pop();
    silt_cleanup_ready(mask);
}

__attribute__((visibility("default")))
void silt_cleanup_unwind(SiltCleanup* checkpoint) {
    uint32_t mask = (uint32_t)sys_signal_mask(0, UINT32_MAX);
    SiltCleanup* cursor = g_silt_cleanup_head;
    while (cursor && cursor != checkpoint) cursor = cursor->previous;
    if (cursor != checkpoint) sys_exit(127);
    while (g_silt_cleanup_head != checkpoint) silt_cleanup_pop();
    silt_cleanup_ready(mask);
}

__attribute__((visibility("default")))
void silt_sys_signal_unwind(uintptr_t target_sp) {
    (void)neva_arch_syscall1(SYS_SIGNAL_UNWIND, target_sp);
}

SiltSysLock g_silt_fd_lock;

void silt_sys_lock(SiltSysLock* lock) {
    uint32_t expected = 0U;
    if (__atomic_compare_exchange_n(&lock->state, &expected, 1U, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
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
