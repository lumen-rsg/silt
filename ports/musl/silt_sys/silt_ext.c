#include "silt_sys_internal.h"
#include "auth-helpers.h"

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

__attribute__((visibility("default")))
int silt_auth_verify_password(const char* username, const char* password,
                              uint32_t* token_out) {
    if (token_out) *token_out = NEVA_INVALID_HANDLE;

    NevaStartupHandleV1 record;
    if (neva_startup_find("auth", &record) != NEVA_STATUS_OK) {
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
