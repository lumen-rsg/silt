//
// authd — privileged authentication and credential-token service
//

#include "libneva.h"

#include "crypt_sha.h"
#include "filesystem_service.h"

#define AUTH_LOGIN 1U
#define AUTH_SESSION_AUTOLOGIN 2U
#define AUTH_SWITCH_USER 3U
#define AUTH_CHANGE_PASSWORD 4U
#define AUTH_CHANGE_PASSWORD_MAX 288U
#define AUTH_ACCOUNT_BUFFER_SIZE 16384U
#define INITD_CONTROL_READY 1U
#define INITD_CONTROL_WATCHDOG 2U
#define AUTH_WATCHDOG_INTERVAL_MS 5000ULL
#define PBKDF2_MIN_ITERATIONS 1000U
#define PBKDF2_DEFAULT_ITERATIONS 10000U
#define PBKDF2_MAX_ITERATIONS 100000U

#define AUTH_MAX_USERNAME 31U
#define AUTH_MIN_PASSWORD_LEN 8U
#define AUTH_MAX_HASH_LEN 160U
#define AUTH_CACHE_CAPACITY 64U
#define AUTH_LOCKOUT_SLOTS AUTH_CACHE_CAPACITY
#define AUTH_LOCKOUT_THRESHOLD 5U
#define AUTH_LOCKOUT_BASE_MS 2000ULL
#define AUTH_LOCKOUT_MAX_MS 60000ULL
#define AUTH_LOCKOUT_RESET_MS 300000ULL
#define AUTH_NS_PER_DAY (86400ULL * 1000000000ULL)
#define AUTH_SHADOW_MAX_UNLIMITED 99999ULL

#define AUTH_KDF_QUEUE_CAP 8U
#define AUTH_ACTIVATION_WORKERS 2U
#define AUTH_DUMMY_BURST_MAX 4U
#define AUTH_DUMMY_WINDOW_MS 1000ULL

#ifndef SILT_AUTHD_SELFTEST
#if NEVA_SILT_MINIMAL
#define SILT_AUTHD_SELFTEST 0
#else
#define SILT_AUTHD_SELFTEST 1
#endif
#endif

#if SILT_AUTHD_SELFTEST
#define AUTH_CACHE_TTL_MS 0ULL
#else
#define AUTH_CACHE_TTL_MS 500ULL
#endif

typedef struct {
    char username[AUTH_MAX_USERNAME + 1U];
    uint32_t hash;
    uint8_t name_len;
    uint16_t uid;
    uint16_t gid;
} AuthPasswdEntry;

typedef struct {
    char username[AUTH_MAX_USERNAME + 1U];
    uint32_t hash_key;
    uint8_t name_len;
    char hash[AUTH_MAX_HASH_LEN + 1U];
    uint32_t hash_len;
    uint8_t locked;
    uint8_t has_lastchg;
    uint8_t has_min;
    uint8_t has_max;
    uint8_t has_warn;
    uint8_t has_inactive;
    uint8_t has_expire;
    uint64_t lastchg;
    uint64_t min_days;
    uint64_t max_days;
    uint64_t warn_days;
    uint64_t inactive_days;
    uint64_t expire_days;
} AuthShadowEntry;

typedef struct {
    uint8_t valid;
    uint8_t name_len;
    uint32_t hash;
    char username[AUTH_MAX_USERNAME + 1U];
    uint32_t fail_count;
    uint64_t last_fail_ms;
    uint64_t lockout_until_ms;
} AuthLockoutEntry;

typedef enum {
    AUTH_KDF_OP_VERIFY = 1,
    AUTH_KDF_OP_DUMMY = 2,
    AUTH_KDF_OP_FORMAT = 3,
} AuthKdfOp;

// Copied KDF job submitted to the dedicated KDF worker thread (SILT-C19).
// Never references USER_IPCBUF_BASE or any IPC window.
typedef struct {
    AuthKdfOp op;
    char password[128];
    size_t pw_len;
    char hash[AUTH_MAX_HASH_LEN + 1U];
    size_t hash_len;
    uint8_t salt[16];
    char result_hash[AUTH_MAX_HASH_LEN + 1U];
    int result_rc;
    uint32_t done_event;
} AuthKdfJob;

// Binary kernel-event mutex protecting shared caches/handles/SHM (no libgcc).
static uint32_t g_auth_lock;

// Persistent reusable 4 KiB SHM region and persistent account file handles.
static uint32_t g_io_shm;
static uint8_t* g_io_mapping;
static uint32_t g_passwd_file;
static uint32_t g_shadow_file;
static char g_scratch_buf[AUTH_ACCOUNT_BUFFER_SIZE];

// Generation-keyed account caches with TTL (SILT-H38 / PERF-SILT-16).
static uint8_t g_passwd_cached;
static uint64_t g_passwd_generation;
static uint64_t g_passwd_checked_ms;
static uint32_t g_passwd_count;
static AuthPasswdEntry g_passwd_entries[AUTH_CACHE_CAPACITY];

static uint8_t g_shadow_cached;
static uint64_t g_shadow_generation;
static uint64_t g_shadow_checked_ms;
static uint32_t g_shadow_count;
static AuthShadowEntry g_shadow_entries[AUTH_CACHE_CAPACITY];

// Per-user lockout table for real accounts only (unknown usernames are
// rate-limited separately so bogus-username floods can never evict a real
// user's lockout or DoS legitimate accounts).
static AuthLockoutEntry g_lockouts[AUTH_LOCKOUT_SLOTS];
static uint32_t g_unknown_fail_count;
static uint64_t g_unknown_last_fail_ms;
static uint64_t g_unknown_lockout_until_ms;

// Token bucket bounding unauthenticated dummy KDF flood rate (SILT-C19).
static uint64_t g_dummy_window_start_ms;
static uint32_t g_dummy_window_count;

// Dedicated KDF worker thread queue (SILT-C19).
static uint32_t g_kdf_lock;
static uint32_t g_kdf_pending_event;
static AuthKdfJob* g_kdf_ring[AUTH_KDF_QUEUE_CAP];
static uint32_t g_kdf_head;
static uint32_t g_kdf_tail;
static uint32_t g_kdf_count;

// Saved immutable startup handles shared across worker threads.
static uint32_t g_authority;
static uint32_t g_system;
static uint32_t g_activation_port;
static uint32_t g_activation_binding;
static uint32_t g_endpoint;
static uint32_t g_filesystem_root;
static uint32_t g_shadow_write_root;

// Saved initd control handle for dedicated watchdog thread (SILT-C19 / GAP-03).
static uint32_t g_control_handle;
static uint32_t g_unit_id;
static uint32_t g_instance_generation;

static void auth_lock(void) {
    while (sys_event_wait(g_auth_lock, NEVA_DEADLINE_INFINITE, 0)
           == NEVA_STATUS_INTERRUPTED) {
    }
}

static void auth_unlock(void) {
    (void)sys_event_signal(g_auth_lock, 1);
}

static void kdf_lock(void) {
    while (sys_event_wait(g_kdf_lock, NEVA_DEADLINE_INFINITE, 0)
           == NEVA_STATUS_INTERRUPTED) {
    }
}

static void kdf_unlock(void) {
    (void)sys_event_signal(g_kdf_lock, 1);
}

static uint32_t fnv1a_bytes(const char* s, size_t len) {
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619U;
    }
    return h;
}

static size_t audit_append_str(char* buf, size_t cap, size_t pos,
                               const char* s) {
    if (!s) return pos;
    for (size_t i = 0; s[i] && pos + 1U < cap; i++) {
        buf[pos++] = s[i];
    }
    buf[pos] = '\0';
    return pos;
}

static size_t audit_append_sanitized(char* buf, size_t cap, size_t pos,
                                     const char* s) {
    if (!s || !s[0]) return audit_append_str(buf, cap, pos, "-");
    for (size_t i = 0; s[i] && i < AUTH_MAX_USERNAME && pos + 1U < cap; i++) {
        char c = s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
            buf[pos++] = c;
        } else {
            buf[pos++] = '?';
        }
    }
    buf[pos] = '\0';
    return pos;
}

static size_t audit_append_u64(char* buf, size_t cap, size_t pos,
                               uint64_t val) {
    char tmp[24];
    size_t n = 0;
    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0 && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (val % 10ULL));
            val /= 10ULL;
        }
    }
    while (n > 0 && pos + 1U < cap) {
        buf[pos++] = tmp[--n];
    }
    buf[pos] = '\0';
    return pos;
}

// Structured security audit logging (GAP-01).
static void auth_audit_log_ts(uint64_t ts_ms, int warn, const char* event,
                              uint32_t pid, uint32_t uid, const char* target,
                              const char* status) {
    char line[224];
    size_t pos = 0;
    line[0] = '\0';
    pos = audit_append_str(line, sizeof(line), pos, "AUDIT: ts_ms=");
    pos = audit_append_u64(line, sizeof(line), pos, ts_ms);
    pos = audit_append_str(line, sizeof(line), pos, " svc=authd event=");
    pos = audit_append_str(line, sizeof(line), pos, event);
    pos = audit_append_str(line, sizeof(line), pos, " pid=");
    pos = audit_append_u64(line, sizeof(line), pos, pid);
    pos = audit_append_str(line, sizeof(line), pos, " uid=");
    pos = audit_append_u64(line, sizeof(line), pos, uid);
    pos = audit_append_str(line, sizeof(line), pos, " target=");
    pos = audit_append_sanitized(line, sizeof(line), pos, target);
    pos = audit_append_str(line, sizeof(line), pos, " status=");
    pos = audit_append_str(line, sizeof(line), pos, status);
    if (warn) {
        neva_log_warn(line);
    } else {
        neva_log_info(line);
    }
}

static void auth_audit_log(uint32_t system, int warn, const char* event,
                           uint32_t pid, uint32_t uid, const char* target,
                           const char* status) {
    uint64_t ts_ms = system ? sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0) : 0ULL;
    auth_audit_log_ts(ts_ms, warn, event, pid, uid, target, status);
}

static int valid_username_chars(const char* s, size_t len) {
    if (!s || len == 0 || len > AUTH_MAX_USERNAME) return 0;
    if (s[0] == '-' || s[0] == '.') return 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
              || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static int parse_uint32(const char* start, const char* end, uint32_t* value) {
    if (!start || !end || start == end || !value) return -1;
    uint32_t result = 0;
    for (const char* cursor = start; cursor < end; cursor++) {
        if (*cursor < '0' || *cursor > '9') return -1;
        if (result > (UINT32_MAX - (uint32_t)(*cursor - '0')) / 10U) return -1;
        result = result * 10U + (uint32_t)(*cursor - '0');
    }
    *value = result;
    return 0;
}

static int parse_optional_u64(const char* start, const char* end,
                              uint8_t* present_out, uint64_t* value_out) {
    *present_out = 0;
    *value_out = 0;
    if (!start || !end || start == end) return 0;
    uint64_t result = 0;
    for (const char* cursor = start; cursor < end; cursor++) {
        if (*cursor < '0' || *cursor > '9') return -1;
        uint64_t digit = (uint64_t)(*cursor - '0');
        if (result > (UINT64_MAX - digit) / 10ULL) return -1;
        result = result * 10ULL + digit;
    }
    *present_out = 1;
    *value_out = result;
    return 0;
}

// Strict /etc/passwd line parser (SC-SEC-07): requires 7 colon-separated
// fields, canonical username, and non-empty numeric UID/GID <= UINT16_MAX.
static int parse_passwd_line(const char* line, size_t len,
                             AuthPasswdEntry* out) {
    if (!line || len == 0 || !out) return -1;
    for (size_t i = 0; i < len; i++) {
        if (line[i] == '\0') return -1;
    }
    const char* fields[7];
    size_t flens[7];
    size_t fidx = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || line[i] == ':') {
            if (fidx >= 7U) return -1;
            fields[fidx] = line + start;
            flens[fidx] = i - start;
            fidx++;
            start = i + 1U;
        }
    }
    if (fidx != 7U) return -1;
    if (!valid_username_chars(fields[0], flens[0])) return -1;

    uint32_t uid = 0;
    uint32_t gid = 0;
    if (parse_uint32(fields[2], fields[2] + flens[2], &uid) < 0
        || parse_uint32(fields[3], fields[3] + flens[3], &gid) < 0
        || uid > UINT16_MAX || gid > UINT16_MAX) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->username, fields[0], flens[0]);
    out->username[flens[0]] = '\0';
    out->name_len = (uint8_t)flens[0];
    out->hash = fnv1a_bytes(fields[0], flens[0]);
    out->uid = (uint16_t)uid;
    out->gid = (uint16_t)gid;
    return 0;
}

static void populate_passwd_cache_locked(const char* data, size_t length,
                                         uint64_t generation, uint64_t now_ms) {
    memset(g_passwd_entries, 0, sizeof(g_passwd_entries));
    g_passwd_count = 0;
    size_t pos = 0;
    while (pos < length && g_passwd_count < AUTH_CACHE_CAPACITY) {
        size_t start = pos;
        while (pos < length && data[pos] != '\n') pos++;
        size_t llen = pos - start;
        if (pos < length) pos++;
        if (llen > 0 && data[start + llen - 1U] == '\r') llen--;
        if (llen == 0) continue;
        AuthPasswdEntry entry;
        if (parse_passwd_line(data + start, llen, &entry) == 0) {
            g_passwd_entries[g_passwd_count++] = entry;
        }
    }
    g_passwd_generation = generation;
    g_passwd_checked_ms = now_ms;
    g_passwd_cached = 1;
}

// Parse /etc/shadow records including aging and expiration fields (GAP-02):
// user:hash:lastchg:min:max:warn:inactive:expire:flag
static int parse_shadow_line(const char* line, size_t len,
                             AuthShadowEntry* out) {
    if (!line || len == 0 || !out) return -1;
    for (size_t i = 0; i < len; i++) {
        if (line[i] == '\0') return -1;
    }
    const char* fields[9];
    size_t flens[9];
    size_t fidx = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || line[i] == ':') {
            if (fidx >= 9U) return -1;
            fields[fidx] = line + start;
            flens[fidx] = i - start;
            fidx++;
            start = i + 1U;
        }
    }
    if (fidx < 2U || !valid_username_chars(fields[0], flens[0])) return -1;

    memset(out, 0, sizeof(*out));
    memcpy(out->username, fields[0], flens[0]);
    out->username[flens[0]] = '\0';
    out->name_len = (uint8_t)flens[0];
    out->hash_key = fnv1a_bytes(fields[0], flens[0]);

    if (flens[1] == 0 || fields[1][0] == '!' || fields[1][0] == '*'
        || flens[1] > AUTH_MAX_HASH_LEN) {
        out->locked = 1;
    } else {
        memcpy(out->hash, fields[1], flens[1]);
        out->hash[flens[1]] = '\0';
        out->hash_len = (uint32_t)flens[1];
    }

    if (fidx >= 3U
        && parse_optional_u64(fields[2], fields[2] + flens[2],
                              &out->has_lastchg, &out->lastchg) < 0) {
        return -1;
    }
    if (fidx >= 4U
        && parse_optional_u64(fields[3], fields[3] + flens[3],
                              &out->has_min, &out->min_days) < 0) {
        return -1;
    }
    if (fidx >= 5U
        && parse_optional_u64(fields[4], fields[4] + flens[4],
                              &out->has_max, &out->max_days) < 0) {
        return -1;
    }
    if (fidx >= 6U
        && parse_optional_u64(fields[5], fields[5] + flens[5],
                              &out->has_warn, &out->warn_days) < 0) {
        return -1;
    }
    if (fidx >= 7U
        && parse_optional_u64(fields[6], fields[6] + flens[6],
                              &out->has_inactive, &out->inactive_days) < 0) {
        return -1;
    }
    if (fidx >= 8U
        && parse_optional_u64(fields[7], fields[7] + flens[7],
                              &out->has_expire, &out->expire_days) < 0) {
        return -1;
    }
    return 0;
}

static void populate_shadow_cache_locked(const char* data, size_t length,
                                         uint64_t generation, uint64_t now_ms) {
    if (g_shadow_count > 0) {
        neva_secure_clear(g_shadow_entries,
                          (size_t)g_shadow_count * sizeof(AuthShadowEntry));
    }
    g_shadow_count = 0;
    size_t pos = 0;
    while (pos < length && g_shadow_count < AUTH_CACHE_CAPACITY) {
        size_t start = pos;
        while (pos < length && data[pos] != '\n') pos++;
        size_t llen = pos - start;
        if (pos < length) pos++;
        if (llen > 0 && data[start + llen - 1U] == '\r') llen--;
        if (llen == 0) continue;
        AuthShadowEntry entry;
        if (parse_shadow_line(data + start, llen, &entry) == 0) {
            g_shadow_entries[g_shadow_count++] = entry;
        }
        neva_secure_clear(&entry, sizeof(entry));
    }
    g_shadow_generation = generation;
    g_shadow_checked_ms = now_ms;
    g_shadow_cached = 1;
}

static void auth_bytes_to_hex(const uint8_t* src, size_t len, char* dst) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        dst[i * 2U] = hex[(src[i] >> 4) & 0x0FU];
        dst[i * 2U + 1U] = hex[src[i] & 0x0FU];
    }
    dst[len * 2U] = '\0';
}

// Constant-time dummy KDF work to mask unknown/locked/expired account timing
// (SC-SEC-08), using HMAC-midstate cached authd_pbkdf2_sha256.
static void dummy_password_work(const char* password, size_t pw_len) {
    static const uint8_t dummy_salt[16] = {
        0x73, 0x69, 0x6c, 0x74, 0x64, 0x75, 0x6d, 0x6d,
        0x79, 0x73, 0x61, 0x6c, 0x74, 0x30, 0x30, 0x31,
    };
    uint8_t computed[32];
    const uint8_t* pw = (const uint8_t*)(password ? password : "");
    (void)authd_pbkdf2_sha256(pw, pw_len, dummy_salt, sizeof(dummy_salt),
                              PBKDF2_DEFAULT_ITERATIONS, computed);
    neva_secure_clear(computed, sizeof(computed));
}

static int verify_shadow_hash(const char* hash, size_t full_len,
                              const char* password, size_t pw_len) {
    static const char scheme[] = "$pbkdf2-sha256$";
    if (!hash || !password || full_len == 0) return -1;
    if (full_len >= 4U && hash[0] == '$'
        && (hash[1] == '5' || hash[1] == '6') && hash[2] == '$') {
        return authd_verify_sha_crypt(password, hash, full_len);
    }
    const char* field = hash;
    const char* line_end = hash + full_len;
    for (size_t i = 0; i < sizeof(scheme) - 1U; i++) {
        if (field + i >= line_end || field[i] != scheme[i]) return -1;
    }
    field += sizeof(scheme) - 1U;

    const char* iteration_end = field;
    while (iteration_end < line_end && *iteration_end != '$') iteration_end++;
    uint32_t iterations = 0;
    if (iteration_end >= line_end
        || parse_uint32(field, iteration_end, &iterations) < 0
        || iterations < PBKDF2_MIN_ITERATIONS
        || iterations > PBKDF2_MAX_ITERATIONS) {
        return -1;
    }

    const char* salt_start = iteration_end + 1;
    const char* salt_end = salt_start;
    while (salt_end < line_end && *salt_end != '$') salt_end++;
    size_t salt_hex_length = (size_t)(salt_end - salt_start);
    if (salt_end >= line_end || salt_hex_length == 0
        || salt_hex_length > 32U || (salt_hex_length & 1U) != 0) {
        return -1;
    }

    const char* hash_start = salt_end + 1;
    if ((size_t)(line_end - hash_start) != 64U) return -1;

    char salt_hex[33];
    char hash_hex[65];
    memcpy(salt_hex, salt_start, salt_hex_length);
    salt_hex[salt_hex_length] = '\0';
    memcpy(hash_hex, hash_start, 64U);
    hash_hex[64] = '\0';

    uint8_t salt[16];
    uint8_t expected[32];
    uint8_t computed[32];
    int salt_length = hex_to_bytes(salt_hex, salt, sizeof(salt));
    int hash_length = hex_to_bytes(hash_hex, expected, sizeof(expected));
    int result = -1;
    if (salt_length > 0 && hash_length == 32
        && authd_pbkdf2_sha256((const uint8_t*)password, pw_len,
                               salt, (size_t)salt_length, iterations,
                               computed) == 0
        && neva_constant_time_equal(computed, expected, sizeof(expected))) {
        result = 0;
    }
    neva_secure_clear(salt_hex, sizeof(salt_hex));
    neva_secure_clear(hash_hex, sizeof(hash_hex));
    neva_secure_clear(salt, sizeof(salt));
    neva_secure_clear(expected, sizeof(expected));
    neva_secure_clear(computed, sizeof(computed));
    return result;
}

static int format_pbkdf2_with_salt(const char* password, size_t pw_len,
                                   const uint8_t salt[16], char* out,
                                   size_t out_cap) {
    if (!password || !salt || !out || out_cap < 128U) return -1;
    uint8_t digest[32];
    int rc = -1;
    if (authd_pbkdf2_sha256((const uint8_t*)password, pw_len,
                            salt, 16U, PBKDF2_MAX_ITERATIONS, digest) == 0) {
        char salt_hex[33];
        char hash_hex[65];
        auth_bytes_to_hex(salt, 16U, salt_hex);
        auth_bytes_to_hex(digest, sizeof(digest), hash_hex);
        size_t pos = 0;
        out[0] = '\0';
        pos = audit_append_str(out, out_cap, pos, "$pbkdf2-sha256$");
        pos = audit_append_u64(out, out_cap, pos, PBKDF2_MAX_ITERATIONS);
        pos = audit_append_str(out, out_cap, pos, "$");
        pos = audit_append_str(out, out_cap, pos, salt_hex);
        pos = audit_append_str(out, out_cap, pos, "$");
        pos = audit_append_str(out, out_cap, pos, hash_hex);
        neva_secure_clear(salt_hex, sizeof(salt_hex));
        neva_secure_clear(hash_hex, sizeof(hash_hex));
        if (pos > 0 && pos + 1U < out_cap) rc = 0;
    }
    neva_secure_clear(digest, sizeof(digest));
    return rc;
}

// ============================================================================
// Dedicated KDF Worker Thread (SILT-C19)
// ============================================================================

static void kdf_worker_thread(uint64_t arg) {
    (void)arg;
    for (;;) {
        while (sys_event_wait(g_kdf_pending_event, NEVA_DEADLINE_INFINITE, 0)
               == NEVA_STATUS_INTERRUPTED) {
        }
        AuthKdfJob* job = NULL;
        kdf_lock();
        if (g_kdf_count > 0) {
            job = g_kdf_ring[g_kdf_head];
            g_kdf_ring[g_kdf_head] = NULL;
            g_kdf_head = (g_kdf_head + 1U) % AUTH_KDF_QUEUE_CAP;
            g_kdf_count--;
        }
        kdf_unlock();
        if (!job) continue;

        if (job->op == AUTH_KDF_OP_VERIFY) {
            job->result_rc = verify_shadow_hash(
                job->hash, job->hash_len, job->password, job->pw_len);
        } else if (job->op == AUTH_KDF_OP_DUMMY) {
            dummy_password_work(job->password, job->pw_len);
            job->result_rc = -1;
        } else if (job->op == AUTH_KDF_OP_FORMAT) {
            job->result_rc = format_pbkdf2_with_salt(
                job->password, job->pw_len, job->salt,
                job->result_hash, sizeof(job->result_hash));
        } else {
            job->result_rc = -1;
        }
        (void)sys_event_signal(job->done_event, 1);
    }
}

static int run_kdf_job_offloaded(AuthKdfJob* job) {
    if (!job || !job->done_event) return -1;
    for (;;) {
        int enqueued = 0;
        kdf_lock();
        if (g_kdf_count < AUTH_KDF_QUEUE_CAP) {
            g_kdf_ring[g_kdf_tail] = job;
            g_kdf_tail = (g_kdf_tail + 1U) % AUTH_KDF_QUEUE_CAP;
            g_kdf_count++;
            enqueued = 1;
        }
        kdf_unlock();
        if (enqueued) break;
        sys_yield();
    }
    (void)sys_event_signal(g_kdf_pending_event, 1);
    while (sys_event_wait(job->done_event, NEVA_DEADLINE_INFINITE, 0)
           == NEVA_STATUS_INTERRUPTED) {
    }
    return job->result_rc;
}

static int dummy_kdf_rate_allows_locked(uint64_t now_ms) {
    if (now_ms < g_dummy_window_start_ms
        || now_ms - g_dummy_window_start_ms >= AUTH_DUMMY_WINDOW_MS) {
        g_dummy_window_start_ms = now_ms;
        g_dummy_window_count = 0;
    }
    if (g_dummy_window_count >= AUTH_DUMMY_BURST_MAX) return 0;
    g_dummy_window_count++;
    return 1;
}

// ============================================================================
// Account Aging, Lockout & Cached File I/O
// ============================================================================

static uint64_t current_epoch_days(uint32_t system) {
    if (!system) return 0ULL;
    uint64_t realtime_ns = sys_rpc(system, SYSTEM_RPC_REALTIME_NS, 0, 0);
    if (realtime_ns == 0ULL || realtime_ns == (uint64_t)-1) return 0ULL;
    return realtime_ns / AUTH_NS_PER_DAY;
}

static int shadow_needs_today(const AuthShadowEntry* entry) {
    if (!entry) return 0;
    if (entry->has_expire && entry->expire_days > 1ULL) return 1;
    if (entry->has_lastchg && entry->lastchg > 0ULL
        && ((entry->has_max && entry->max_days > 0ULL)
            || (entry->has_min && entry->min_days > 0ULL))) {
        return 1;
    }
    return 0;
}

static int shadow_account_expired(const AuthShadowEntry* entry,
                                  uint64_t today_days) {
    if (!entry) return 1;
    if (entry->has_expire && entry->expire_days > 0ULL) {
        if (entry->expire_days == 1ULL) return 1;
        if (today_days == 0ULL || today_days >= entry->expire_days) return 1;
    }
    return 0;
}

static int shadow_password_must_change(const AuthShadowEntry* entry) {
    return entry && entry->has_lastchg && entry->lastchg == 0ULL;
}

static int shadow_password_expired(const AuthShadowEntry* entry,
                                   uint64_t today_days) {
    if (!entry) return 1;
    if (shadow_password_must_change(entry)) return 1;
    if (entry->has_lastchg && entry->lastchg > 0ULL
        && entry->has_max && entry->max_days > 0ULL) {
        if (today_days == 0ULL) {
            // Fail closed on finite password max-age policies without RTC,
            // while preserving the 99999-day unlimited sentinel.
            return entry->max_days < AUTH_SHADOW_MAX_UNLIMITED ? 1 : 0;
        }
        uint64_t limit = entry->lastchg;
        if (entry->max_days > UINT64_MAX - limit) return 0;
        limit += entry->max_days;
        if (entry->has_inactive) {
            if (entry->inactive_days > UINT64_MAX - limit) return 0;
            limit += entry->inactive_days;
        }
        if (today_days > limit) return 1;
    }
    return 0;
}

static int shadow_password_too_young(const AuthShadowEntry* entry,
                                     uint64_t today_days) {
    if (!entry) return 1;
    if (!entry->has_lastchg || entry->lastchg == 0ULL
        || !entry->has_min || entry->min_days == 0ULL) {
        return 0;
    }
    if (today_days == 0ULL || today_days < entry->lastchg) return 1;
    return (today_days - entry->lastchg) < entry->min_days ? 1 : 0;
}

static const AuthPasswdEntry* lookup_passwd_locked(const char* username,
                                                   uint8_t ulen,
                                                   uint32_t uhash);

static int lockout_slot_is_expired(const AuthLockoutEntry* e, uint64_t now_ms) {
    if (!e->valid) return 1;
    if (now_ms < e->lockout_until_ms) return 0;
    if (e->fail_count == 0U) return 1;
    if (now_ms >= e->last_fail_ms
        && now_ms - e->last_fail_ms >= AUTH_LOCKOUT_RESET_MS) {
        return 1;
    }
    return 0;
}

// Per-user brute-force lockout & exponential backoff for real accounts
// (SC-SEC-08). Unknown usernames never enter g_lockouts[]. Never evicts an
// actively locked-out slot (now_ms < lockout_until_ms).
static AuthLockoutEntry* lockout_find_or_alloc_locked(const char* username,
                                                      uint8_t ulen,
                                                      uint32_t uhash,
                                                      uint64_t now_ms) {
    AuthLockoutEntry* empty = NULL;
    AuthLockoutEntry* oldest_expired = NULL;
    AuthLockoutEntry* oldest_deleted = NULL;
    AuthLockoutEntry* lowest_unlocked = NULL;
    for (uint32_t i = 0; i < AUTH_LOCKOUT_SLOTS; i++) {
        AuthLockoutEntry* e = &g_lockouts[i];
        if (e->valid && e->hash == uhash && e->name_len == ulen
            && memcmp(e->username, username, ulen) == 0) {
            if (now_ms >= e->last_fail_ms
                && now_ms - e->last_fail_ms >= AUTH_LOCKOUT_RESET_MS
                && now_ms >= e->lockout_until_ms) {
                e->fail_count = 0;
                e->lockout_until_ms = 0;
            }
            return e;
        }
        if (!e->valid) {
            if (!empty) empty = e;
        } else if (lockout_slot_is_expired(e, now_ms)) {
            if (!oldest_expired
                || e->last_fail_ms < oldest_expired->last_fail_ms) {
                oldest_expired = e;
            }
        } else if (now_ms >= e->lockout_until_ms) {
            if (!lookup_passwd_locked(e->username, e->name_len, e->hash)) {
                if (!oldest_deleted
                    || e->last_fail_ms < oldest_deleted->last_fail_ms) {
                    oldest_deleted = e;
                }
            } else if (!lowest_unlocked
                       || e->fail_count < lowest_unlocked->fail_count
                       || (e->fail_count == lowest_unlocked->fail_count
                           && e->last_fail_ms < lowest_unlocked->last_fail_ms)) {
                lowest_unlocked = e;
            }
        }
    }
    AuthLockoutEntry* slot = empty ? empty
        : oldest_expired ? oldest_expired
        : oldest_deleted ? oldest_deleted
        : lowest_unlocked;
    if (!slot) return NULL;
    memset(slot, 0, sizeof(*slot));
    slot->valid = 1;
    slot->name_len = ulen;
    slot->hash = uhash;
    memcpy(slot->username, username, ulen);
    slot->username[ulen] = '\0';
    return slot;
}

static int lockout_is_blocked_locked(const char* username, uint8_t ulen,
                                     uint32_t uhash, uint64_t now_ms) {
    for (uint32_t i = 0; i < AUTH_LOCKOUT_SLOTS; i++) {
        AuthLockoutEntry* e = &g_lockouts[i];
        if (e->valid && e->hash == uhash && e->name_len == ulen
            && memcmp(e->username, username, ulen) == 0) {
            return now_ms < e->lockout_until_ms ? 1 : 0;
        }
    }
    return 0;
}

static void lockout_record_failure_locked(const char* username, uint8_t ulen,
                                          uint32_t uhash, uint64_t now_ms) {
    AuthLockoutEntry* e = lockout_find_or_alloc_locked(
        username, ulen, uhash, now_ms);
    if (!e) return;
    if (e->fail_count < UINT32_MAX) e->fail_count++;
    e->last_fail_ms = now_ms;
    if (e->fail_count >= AUTH_LOCKOUT_THRESHOLD) {
        uint32_t shift = e->fail_count - AUTH_LOCKOUT_THRESHOLD;
        if (shift > 5U) shift = 5U;
        uint64_t delay = AUTH_LOCKOUT_BASE_MS << shift;
        if (delay > AUTH_LOCKOUT_MAX_MS) delay = AUTH_LOCKOUT_MAX_MS;
        e->lockout_until_ms = now_ms + delay;
    }
}

// Separate exponential backoff for unknown/nonexistent usernames so bogus
// login floods throttle themselves without ever touching valid users' slots.
static int lockout_unknown_is_blocked_locked(uint64_t now_ms) {
    return now_ms < g_unknown_lockout_until_ms ? 1 : 0;
}

static void lockout_record_unknown_failure_locked(uint64_t now_ms) {
    if (now_ms >= g_unknown_last_fail_ms
        && now_ms - g_unknown_last_fail_ms >= AUTH_LOCKOUT_RESET_MS
        && now_ms >= g_unknown_lockout_until_ms) {
        g_unknown_fail_count = 0;
    }
    if (g_unknown_fail_count < UINT32_MAX) g_unknown_fail_count++;
    g_unknown_last_fail_ms = now_ms;
    if (g_unknown_fail_count >= AUTH_LOCKOUT_THRESHOLD) {
        uint32_t shift = g_unknown_fail_count - AUTH_LOCKOUT_THRESHOLD;
        if (shift > 5U) shift = 5U;
        uint64_t delay = AUTH_LOCKOUT_BASE_MS << shift;
        if (delay > AUTH_LOCKOUT_MAX_MS) delay = AUTH_LOCKOUT_MAX_MS;
        g_unknown_lockout_until_ms = now_ms + delay;
    }
}

static void lockout_record_success_locked(const char* username, uint8_t ulen,
                                          uint32_t uhash) {
    for (uint32_t i = 0; i < AUTH_LOCKOUT_SLOTS; i++) {
        AuthLockoutEntry* e = &g_lockouts[i];
        if (e->valid && e->hash == uhash && e->name_len == ulen
            && memcmp(e->username, username, ulen) == 0) {
            memset(e, 0, sizeof(*e));
            return;
        }
    }
}

static uint32_t resolve_account_path(uint32_t root, const char* path,
                                     uint32_t flags, uint32_t rights,
                                     NevaStatus* status) {
    size_t path_length = strlen(path);
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + 64];
    if (!root || path_length == 0 || path_length > 64 || !status) return 0;
    NevaFsResolveV1* resolve = (NevaFsResolveV1*)payload;
    memset(resolve, 0, sizeof(*resolve));
    *resolve = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*resolve),
        .path_offset = sizeof(*resolve),
        .path_length = (uint16_t)path_length,
        .resolve_flags = flags,
        .requested_rights = rights | HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*resolve), path, path_length);
    NevaServiceResult opened = sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, (uint32_t)(sizeof(*resolve) + path_length), NEVA_DEADLINE_INFINITE);
    *status = opened.status;
    return opened.status == NEVA_STATUS_OK ? opened.handle : 0;
}

static int init_io_shm(void) {
    g_io_shm = sys_shm_create(4096U);
    if (!g_io_shm) return -1;
    g_io_mapping = (uint8_t*)sys_shm_map(g_io_shm);
    if (!g_io_mapping || g_io_mapping == (void*)-1) {
        (void)sys_handle_close(g_io_shm);
        g_io_shm = 0;
        g_io_mapping = NULL;
        return -1;
    }
    return 0;
}

// Persistent handle + generation-checked reader (SILT-H38 / PERF-SILT-16).
// Re-opens transparently if vfsd/fsd restarts (STALE / PEER_RESTARTED).
static int read_file_persistent_locked(uint32_t root, const char* path,
                                       uint32_t* persistent_handle,
                                       int is_secret, char* buffer,
                                       size_t capacity, uint64_t cached_gen,
                                       int have_cache, uint64_t* gen_out,
                                       int* cache_hit_out) {
    if (cache_hit_out) *cache_hit_out = 0;
    NevaRemoteFileInfoV1 info;
    NevaStatus qst = NEVA_STATUS_BAD_HANDLE;

    if (*persistent_handle) {
        qst = sys_service_call(
            *persistent_handle, REMOTE_FILE_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
            NEVA_DEADLINE_INFINITE).status;
        if (qst != NEVA_STATUS_OK) {
            (void)sys_handle_close(*persistent_handle);
            *persistent_handle = 0;
        }
    }
    if (!*persistent_handle) {
        NevaStatus rst = NEVA_STATUS_OK;
        uint32_t file = resolve_account_path(
            root, path, 0, HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ,
            &rst);
        if (!file || rst != NEVA_STATUS_OK) {
            if (file) (void)sys_handle_close(file);
            return -1;
        }
        qst = sys_service_call(
            file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status;
        if (qst != NEVA_STATUS_OK) {
            (void)sys_handle_close(file);
            return -1;
        }
        *persistent_handle = file;
    }

    if (info.magic != NEVA_FILE_INFO_MAGIC || info.byte_size == 0
        || info.byte_size >= capacity) {
        return -1;
    }
    if (gen_out) *gen_out = info.change_generation;
    if (have_cache && info.change_generation != 0
        && info.change_generation == cached_gen) {
        if (cache_hit_out) *cache_hit_out = 1;
        return 0;
    }
    if (!g_io_shm || !g_io_mapping) return -1;

    uint64_t total = info.byte_size;
    uint64_t offset = 0U;
    uint32_t max_chunk_used = 0U;
    NevaStatus status = NEVA_STATUS_OK;
    while (status == NEVA_STATUS_OK && offset < total) {
        uint32_t chunk = (uint32_t)(total - offset > 4096U ? 4096U : total - offset);
        uint32_t transfer = sys_handle_dup(
            g_io_shm,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            status = NEVA_STATUS_NO_MEMORY;
            break;
        }
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .offset = offset,
            .data_region_handle = transfer,
            .data_length = chunk,
            .expected_change_generation = info.change_generation,
        };
        status = sys_service_call(
            *persistent_handle, REMOTE_FILE_RPC_READ_AT,
            (uint64_t)(uintptr_t)&io, 0, transfer, sizeof(io),
            NEVA_DEADLINE_INFINITE).status;
        (void)sys_handle_close(transfer);
        if (status == NEVA_STATUS_OK) {
            memcpy(buffer + offset, g_io_mapping, chunk);
            if (chunk > max_chunk_used) max_chunk_used = chunk;
            offset += chunk;
        }
    }
    if (is_secret && max_chunk_used > 0U) {
        neva_secure_clear(g_io_mapping, max_chunk_used);
    }
    if (status != NEVA_STATUS_OK) {
        // Provider may have restarted mid-read; drop handle for fresh reopen.
        (void)sys_handle_close(*persistent_handle);
        *persistent_handle = 0;
        return -1;
    }
    int length = (int)total;
    buffer[length] = '\0';
    return length;
}

static int ensure_passwd_cache_locked(uint32_t root, uint64_t now_ms) {
#if !SILT_AUTHD_SELFTEST
    if (g_passwd_cached
        && now_ms >= g_passwd_checked_ms
        && now_ms - g_passwd_checked_ms < AUTH_CACHE_TTL_MS) {
        return 0;
    }
#endif
    uint64_t gen = 0;
    int hit = 0;
    int len = read_file_persistent_locked(
        root, "/etc/passwd", &g_passwd_file, 0, g_scratch_buf,
        sizeof(g_scratch_buf), g_passwd_generation, g_passwd_cached,
        &gen, &hit);
    if (len < 0) return -1;
    if (!hit) {
        populate_passwd_cache_locked(g_scratch_buf, (size_t)len, gen, now_ms);
    } else {
        g_passwd_checked_ms = now_ms;
    }
    return 0;
}

static int ensure_shadow_cache_locked(uint32_t root, uint64_t now_ms) {
#if !SILT_AUTHD_SELFTEST
    if (g_shadow_cached
        && now_ms >= g_shadow_checked_ms
        && now_ms - g_shadow_checked_ms < AUTH_CACHE_TTL_MS) {
        return 0;
    }
#endif
    uint64_t gen = 0;
    int hit = 0;
    int len = read_file_persistent_locked(
        root, "/etc/shadow", &g_shadow_file, 1, g_scratch_buf,
        sizeof(g_scratch_buf), g_shadow_generation, g_shadow_cached,
        &gen, &hit);
    if (len < 0) return -1;
    if (!hit) {
        populate_shadow_cache_locked(g_scratch_buf, (size_t)len, gen, now_ms);
        neva_secure_clear(g_scratch_buf, (size_t)len + 1U);
    } else {
        g_shadow_checked_ms = now_ms;
    }
    return 0;
}

static const AuthPasswdEntry* lookup_passwd_locked(const char* username,
                                                   uint8_t ulen,
                                                   uint32_t uhash) {
    for (uint32_t i = 0; i < g_passwd_count; i++) {
        const AuthPasswdEntry* e = &g_passwd_entries[i];
        if (e->hash == uhash && e->name_len == ulen
            && memcmp(e->username, username, ulen) == 0) {
            return e;
        }
    }
    return NULL;
}

static const AuthShadowEntry* lookup_shadow_locked(const char* username,
                                                   uint8_t ulen,
                                                   uint32_t uhash) {
    for (uint32_t i = 0; i < g_shadow_count; i++) {
        const AuthShadowEntry* e = &g_shadow_entries[i];
        if (e->hash_key == uhash && e->name_len == ulen
            && memcmp(e->username, username, ulen) == 0) {
            return e;
        }
    }
    return NULL;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

// Verify autologin proof handle belongs to authd's own activation port
// (SYS-01 / SC-SEC-01). Kernel verifies remote->port == activation_port
// atomically and populates NevaRemoteObjectInfoV2 including port_id.
static int verify_autologin_proof(uint32_t activation_port,
                                  uint32_t proof_handle) {
    if (!activation_port || !proof_handle) return 0;
    NevaRemoteObjectInfoV2 proof = { 0 };
    if ((NevaStatus)(int64_t)sys_rpc5(
            activation_port, SERVICE_PORT_RPC_VERIFY_REMOTE,
            proof_handle, (uint64_t)(uintptr_t)&proof, sizeof(proof))
            != NEVA_STATUS_OK) {
        return 0;
    }
    if (proof.magic != NEVA_REMOTE_INFO_MAGIC
        || proof.object_type != NEVA_OBJECT_TYPE_REMOTE_OBJECT
        || proof.interface_id != NEVA_AUTH_INTERFACE_ID
        || proof.object_id != NEVA_SESSION_AUTOLOGIN_OBJECT_ID
        || proof.rights != 1U
        || proof.port_id == 0) {
        return 0;
    }
    return 1;
}

static int verify_account_view(uint32_t root, uint64_t now_ms) {
    NevaStartupHandleV1 record;
    NevaStartupHandleV1 forbidden;
    uint64_t passwd_gen = 0;
    uint64_t shadow_gen = 0;
    if (neva_startup_find("vfs", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("catalog", &forbidden) != NEVA_STATUS_NOT_FOUND
        || neva_startup_find("fs.root", &record) != NEVA_STATUS_OK
        || record.handle != root
        || record.object_type != NEVA_OBJECT_TYPE_NAMESPACE_VIEW
        || (record.rights & HANDLE_RIGHT_TRANSFER) != 0) {
        return -1;
    }

#if SILT_AUTHD_SELFTEST
    NevaRemoteObjectInfoV2 remote;
    NevaNamespaceInfoV1 info;
    uint32_t expected_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
        | HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ;
    if (sys_ns_lookup("named") != NEVA_INVALID_HANDLE
        || (NevaStatus)(int64_t)sys_rpc(
               root, REMOTE_OBJECT_RPC_QUERY,
               (uint64_t)(uintptr_t)&remote, sizeof(remote)) != NEVA_STATUS_OK
        || remote.interface_id != NEVA_NAMESPACE_INTERFACE_ID
        || remote.object_id <= NEVA_NAMESPACE_UNIT_VIEW_BASE
        || remote.object_id > NEVA_NAMESPACE_UNIT_VIEW_BASE
                                + NEVA_NAMESPACE_UNIT_VIEW_COUNT
        || sys_service_call(
               root, NAMESPACE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
               0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
               != NEVA_STATUS_OK
        || info.namespace_id != remote.object_id || info.generation != 1
        || info.mount_count != 2 || info.grant_count != 2
        || (info.rights & expected_rights) != expected_rights
        || (info.rights & HANDLE_RIGHT_EXECUTE_MAP) != 0
        || info.root_provider_id == 0
        || info.root_object_id == 0) {
        return -1;
    }
#endif

    // Preload /etc/passwd and /etc/shadow caches and retain persistent handles
    // (SILT-H38: cuts startup VFS IPCs from 15+ down to 6).
    int passwd_len = read_file_persistent_locked(
        root, "/etc/passwd", &g_passwd_file, 0, g_scratch_buf,
        sizeof(g_scratch_buf), 0, 0, &passwd_gen, NULL);
    if (passwd_len < 7 || strncmp(g_scratch_buf, "root:x:", 7) != 0) {
        return -1;
    }
    populate_passwd_cache_locked(g_scratch_buf, (size_t)passwd_len,
                                 passwd_gen, now_ms);

    int shadow_len = read_file_persistent_locked(
        root, "/etc/shadow", &g_shadow_file, 1, g_scratch_buf,
        sizeof(g_scratch_buf), 0, 0, &shadow_gen, NULL);
    if (shadow_len < 5 || strncmp(g_scratch_buf, "root:", 5) != 0) {
        if (shadow_len > 0) neva_secure_clear(g_scratch_buf, (size_t)shadow_len + 1U);
        return -1;
    }
    populate_shadow_cache_locked(g_scratch_buf, (size_t)shadow_len,
                                 shadow_gen, now_ms);
    neva_secure_clear(g_scratch_buf, (size_t)shadow_len + 1U);

#if SILT_AUTHD_SELFTEST
    static const char* denied_paths[] = {
        "/test.txt", "/bin/true", "/dev/null", "/proc/self", "/tmp/b6.tmp",
    };
    for (uint32_t index = 0;
         index < sizeof(denied_paths) / sizeof(denied_paths[0]); index++) {
        NevaStatus status;
        uint32_t leaked = resolve_account_path(
            root, denied_paths[index], 0,
            HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ, &status);
        if (leaked) (void)sys_handle_close(leaked);
        if (leaked || status != NEVA_STATUS_NOT_FOUND) return -1;
    }
    NevaStatus status;
    uint32_t escaped = resolve_account_path(
        root, "/etc/../test.txt", 0, HANDLE_RIGHT_READ_DATA, &status);
    if (escaped) (void)sys_handle_close(escaped);
    if (escaped || status != NEVA_STATUS_INVALID_ARGUMENT) return -1;
    uint32_t writable = resolve_account_path(
        root, "/etc/passwd", 0, HANDLE_RIGHT_WRITE_DATA, &status);
    if (writable) (void)sys_handle_close(writable);
    if (writable || status != NEVA_STATUS_ACCESS_DENIED) return -1;
    uint32_t executable = resolve_account_path(
        root, "/etc/passwd", 0, HANDLE_RIGHT_EXECUTE_MAP, &status);
    if (executable) (void)sys_handle_close(executable);
    if (executable || status != NEVA_STATUS_ACCESS_DENIED) return -1;
    uint32_t directory = resolve_account_path(
        root, "/etc", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
            | HANDLE_RIGHT_METADATA_READ,
        &status);
    NevaStatus mutation = directory ? sys_service_call(
        directory, DIRECTORY_RPC_CREATE, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE).status : status;
    if (directory) (void)sys_handle_close(directory);
    return status == NEVA_STATUS_OK && mutation == NEVA_STATUS_ACCESS_DENIED
            && sys_service_call(
                   root, NAMESPACE_RPC_REPLACE_MOUNTS, 0, 0, 0, 0,
                   NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_ACCESS_DENIED
        ? 0 : -1;
#else
    return 0;
#endif
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) {
        neva_log_u64(NEVA_LOG_ERR, "authd: readiness status=",
                     (uint64_t)(int64_t)result.status);
        neva_log_err("authd: readiness failed");
        sys_exit(1);
    }
    g_control_handle = control;
    g_unit_id = startup->unit_id;
    g_instance_generation = startup->instance_generation;
}

// Dedicated watchdog thread (SILT-C19): completely decoupled from KDF CPU load
// so slow password hashes never trigger initd's 30 s watchdog rescue kill.
static void watchdog_thread(uint64_t arg) {
    (void)arg;
    for (;;) {
        sys_sleep((uint32_t)AUTH_WATCHDOG_INTERVAL_MS);
        if (!g_control_handle) continue;
        uint64_t now_ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);
        uint64_t deadline = (now_ms + 2000ULL) * 1000000ULL;
        (void)sys_service_call(
            g_control_handle, INITD_CONTROL_WATCHDOG, g_unit_id,
            g_instance_generation, 0, 0, deadline);
    }
}

static int valid_new_password(const char* pw, size_t len) {
    if (!pw || len < AUTH_MIN_PASSWORD_LEN || len >= 128U) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)pw[i];
        if (c < 0x20U || c == 0x7FU || c == ':') return 0;
    }
    return 1;
}

static int fetch_salt_entropy(uint32_t system, uint8_t salt[16]) {
    if (!system) return -1;
    uint64_t ent_st = sys_rpc(system, SYSTEM_RPC_ENTROPY_STATUS, 0, 0);
    if ((ent_st & NEVA_ENTROPY_STATUS_READY) == 0ULL) return -1;
    int64_t got = (int64_t)sys_rpc5(
        system, SYSTEM_RPC_ENTROPY, (uint64_t)(uintptr_t)salt, 16U, 0);
    if (got != 16) {
        neva_secure_clear(salt, 16U);
        return -1;
    }
    return 0;
}

static void remove_etc_temp_file(uint32_t etc_dir, const char* name,
                                 uint16_t name_len) {
    if (!etc_dir || !name || name_len == 0 || name_len > 32U) return;
    NevaDirectoryInfoV1 dinfo = { 0 };
    if (sys_service_call(
            etc_dir, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dinfo,
            0, 0, sizeof(dinfo), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK) {
        return;
    }
    _Alignas(8) uint8_t mut[sizeof(NevaFsMutationV1) + 32U];
    NevaFsMutationV1* req = (NevaFsMutationV1*)mut;
    memset(req, 0, sizeof(*req));
    *req = (NevaFsMutationV1){
        .magic = NEVA_MUTATION_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .name_offset = sizeof(*req),
        .name_length = name_len,
        .kind = NEVA_FS_KIND_FILE,
        .expected_directory_generation = dinfo.directory_generation,
    };
    memcpy(mut + sizeof(*req), name, name_len);
    (void)sys_service_call(
        etc_dir, DIRECTORY_RPC_REMOVE, (uint64_t)(uintptr_t)mut,
        0, 0, (uint32_t)(sizeof(*req) + name_len), NEVA_DEADLINE_INFINITE);
}

// Atomically rewrite a single user's hash (and lastchg) in /etc/shadow by
// writing /etc/.shadow.tmp (0600 root:root), syncing, checking optimistic
// change_generation on /etc/shadow, and renaming into place.
// Caller holds g_auth_lock.
static NevaStatus update_shadow_password_locked(uint32_t write_root,
                                                const char* username,
                                                const char* new_hash,
                                                uint64_t today_days) {
    static const char tmp_name[] = ".shadow.tmp";
    static const char shadow_name[] = "shadow";
    static const uint16_t tmp_len = (uint16_t)(sizeof(tmp_name) - 1U);
    static const uint16_t shadow_len = (uint16_t)(sizeof(shadow_name) - 1U);
    static char updated_buf[AUTH_ACCOUNT_BUFFER_SIZE];
    if (!write_root || !g_io_shm || !g_io_mapping) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    NevaStatus status = NEVA_STATUS_OK;
    uint32_t etc_dir = resolve_account_path(
        write_root, "/etc", NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE
            | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_METADATA_READ,
        &status);
    if (!etc_dir || status != NEVA_STATUS_OK) {
        if (etc_dir) (void)sys_handle_close(etc_dir);
        return status == NEVA_STATUS_OK ? NEVA_STATUS_ACCESS_DENIED : status;
    }

    uint32_t file = resolve_account_path(
        write_root, "/etc/shadow", 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_METADATA_READ, &status);
    if (!file || status != NEVA_STATUS_OK) {
        if (file) (void)sys_handle_close(file);
        (void)sys_handle_close(etc_dir);
        return status == NEVA_STATUS_OK ? NEVA_STATUS_ACCESS_DENIED : status;
    }

    NevaRemoteFileInfoV1 info = { 0 };
    if (sys_service_call(
            file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || info.magic != NEVA_FILE_INFO_MAGIC || info.byte_size == 0
        || info.byte_size >= sizeof(g_scratch_buf)) {
        (void)sys_handle_close(file);
        (void)sys_handle_close(etc_dir);
        return NEVA_STATUS_IO;
    }

    uint64_t off = 0;
    uint32_t max_chunk_used = 0;
    while (off < info.byte_size) {
        uint32_t chunk = (uint32_t)(info.byte_size - off > 4096U
                                        ? 4096U : info.byte_size - off);
        uint32_t transfer = sys_handle_dup(
            g_io_shm,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            status = NEVA_STATUS_NO_MEMORY;
            break;
        }
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .offset = off,
            .data_region_handle = transfer,
            .data_length = chunk,
            .expected_change_generation = info.change_generation,
        };
        status = sys_service_call(
            file, REMOTE_FILE_RPC_READ_AT, (uint64_t)(uintptr_t)&io,
            0, transfer, sizeof(io), NEVA_DEADLINE_INFINITE).status;
        (void)sys_handle_close(transfer);
        if (status != NEVA_STATUS_OK) break;
        memcpy(g_scratch_buf + off, g_io_mapping, chunk);
        if (chunk > max_chunk_used) max_chunk_used = chunk;
        off += chunk;
    }
    if (max_chunk_used > 0U) neva_secure_clear(g_io_mapping, max_chunk_used);
    if (status != NEVA_STATUS_OK) {
        if (off > 0) neva_secure_clear(g_scratch_buf, (size_t)off);
        (void)sys_handle_close(file);
        (void)sys_handle_close(etc_dir);
        return status;
    }

    size_t ulen = strlen(username);
    size_t slen = (size_t)info.byte_size;
    size_t pos = 0;
    size_t dpos = 0;
    int replaced = 0;
    int overflow = 0;
    while (pos < slen) {
        size_t start = pos;
        while (pos < slen && g_scratch_buf[pos] != '\n') pos++;
        int has_nl = pos < slen;
        size_t llen = pos - start;
        if (has_nl) pos++;

        const char* line = g_scratch_buf + start;
        if (!replaced && llen > ulen + 1U && line[ulen] == ':'
            && memcmp(line, username, ulen) == 0) {
            size_t c2 = ulen + 1U;
            while (c2 < llen && line[c2] != ':') c2++;
            size_t c3 = c2 < llen ? c2 + 1U : llen;
            while (c3 < llen && line[c3] != ':') c3++;

            char rebuilt[AUTH_MAX_USERNAME + AUTH_MAX_HASH_LEN + 96U];
            size_t rpos = 0;
            rebuilt[0] = '\0';
            rpos = audit_append_str(rebuilt, sizeof(rebuilt), rpos, username);
            rpos = audit_append_str(rebuilt, sizeof(rebuilt), rpos, ":");
            rpos = audit_append_str(rebuilt, sizeof(rebuilt), rpos, new_hash);
            if (c2 < llen) {
                rpos = audit_append_str(rebuilt, sizeof(rebuilt), rpos, ":");
                if (today_days > 0ULL) {
                    rpos = audit_append_u64(rebuilt, sizeof(rebuilt), rpos,
                                            today_days);
                } else if (c3 > c2 + 1U) {
                    size_t lclen = c3 - (c2 + 1U);
                    if (lclen == 1U && line[c2 + 1U] == '0') {
                        rpos = audit_append_str(rebuilt, sizeof(rebuilt), rpos,
                                                "1");
                    } else if (rpos + lclen + 1U < sizeof(rebuilt)) {
                        memcpy(rebuilt + rpos, line + c2 + 1U, lclen);
                        rpos += lclen;
                        rebuilt[rpos] = '\0';
                    }
                }
                if (c3 < llen) {
                    size_t tail = llen - c3;
                    if (rpos + tail + 1U < sizeof(rebuilt)) {
                        memcpy(rebuilt + rpos, line + c3, tail);
                        rpos += tail;
                        rebuilt[rpos] = '\0';
                    } else {
                        overflow = 1;
                    }
                }
            }
            if (overflow || dpos + rpos + (has_nl ? 1U : 0U) >= sizeof(updated_buf)) {
                neva_secure_clear(rebuilt, sizeof(rebuilt));
                overflow = 1;
                break;
            }
            memcpy(updated_buf + dpos, rebuilt, rpos);
            dpos += rpos;
            neva_secure_clear(rebuilt, sizeof(rebuilt));
            replaced = 1;
        } else {
            if (dpos + llen + (has_nl ? 1U : 0U) >= sizeof(updated_buf)) {
                overflow = 1;
                break;
            }
            memcpy(updated_buf + dpos, line, llen);
            dpos += llen;
        }
        if (has_nl) updated_buf[dpos++] = '\n';
    }
    neva_secure_clear(g_scratch_buf, slen);

    if (overflow || !replaced) {
        if (dpos > 0) neva_secure_clear(updated_buf, dpos);
        (void)sys_handle_close(file);
        (void)sys_handle_close(etc_dir);
        return overflow ? NEVA_STATUS_NO_MEMORY : NEVA_STATUS_NOT_FOUND;
    }

    // Create /etc/.shadow.tmp with mode 0600 root:root; remove any stale temp
    // left behind by a prior crash and retry once.
    uint32_t tmp_file = 0;
    NevaStatus wst = NEVA_STATUS_OK;
    for (int attempt = 0; attempt < 2; attempt++) {
        NevaDirectoryInfoV1 dinfo = { 0 };
        wst = sys_service_call(
            etc_dir, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dinfo,
            0, 0, sizeof(dinfo), NEVA_DEADLINE_INFINITE).status;
        if (wst != NEVA_STATUS_OK) break;

        _Alignas(8) uint8_t mut[sizeof(NevaFsMutationV1) + sizeof(tmp_name)];
        NevaFsMutationV1* req = (NevaFsMutationV1*)mut;
        memset(req, 0, sizeof(*req));
        *req = (NevaFsMutationV1){
            .magic = NEVA_MUTATION_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*req),
            .name_offset = sizeof(*req),
            .name_length = tmp_len,
            .kind = NEVA_FS_KIND_FILE,
            .flags = NEVA_MUTATION_FLAG_SET_OWNER,
            .requested_rights = HANDLE_RIGHT_WRITE_DATA
                | HANDLE_RIGHT_METADATA_READ,
            .mode = 0600U,
            .expected_directory_generation = dinfo.directory_generation,
            .owner_uid = 0U,
            .owner_gid = 0U,
        };
        memcpy(mut + sizeof(*req), tmp_name, tmp_len);
        NevaServiceResult created = sys_service_call(
            etc_dir, DIRECTORY_RPC_CREATE, (uint64_t)(uintptr_t)mut,
            0, 0, (uint32_t)(sizeof(*req) + tmp_len), NEVA_DEADLINE_INFINITE);
        if (created.status == NEVA_STATUS_OK && created.handle) {
            tmp_file = created.handle;
            wst = NEVA_STATUS_OK;
            break;
        }
        if (created.handle) (void)sys_handle_close(created.handle);
        wst = created.status == NEVA_STATUS_OK ? NEVA_STATUS_IO : created.status;
        if (wst == NEVA_STATUS_ALREADY_EXISTS && attempt == 0) {
            remove_etc_temp_file(etc_dir, tmp_name, tmp_len);
            continue;
        }
        break;
    }

    int tmp_created = (tmp_file != 0);
    uint32_t max_wchunk = 0;
    if (wst == NEVA_STATUS_OK && tmp_file) {
        NevaRemoteFileInfoV1 tinfo = { 0 };
        wst = sys_service_call(
            tmp_file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&tinfo,
            0, 0, sizeof(tinfo), NEVA_DEADLINE_INFINITE).status;
        uint64_t expected_gen = tinfo.change_generation;
        uint64_t woff = 0;
        while (wst == NEVA_STATUS_OK && woff < dpos) {
            uint32_t chunk = (uint32_t)(dpos - woff > 4096U
                                            ? 4096U : dpos - woff);
            uint32_t transfer = sys_handle_dup(
                g_io_shm,
                HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
            if (!transfer) {
                wst = NEVA_STATUS_NO_MEMORY;
                break;
            }
            memcpy(g_io_mapping, updated_buf + woff, chunk);
            if (chunk > max_wchunk) max_wchunk = chunk;
            NevaFileIoV1 wio = {
                .magic = NEVA_FILE_IO_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(wio),
                .offset = woff,
                .data_region_handle = transfer,
                .data_length = chunk,
                .expected_change_generation = expected_gen,
            };
            wst = sys_service_call(
                tmp_file, REMOTE_FILE_RPC_WRITE_AT, (uint64_t)(uintptr_t)&wio,
                0, transfer, sizeof(wio), NEVA_DEADLINE_INFINITE).status;
            (void)sys_handle_close(transfer);
            if (wst != NEVA_STATUS_OK) break;
            woff += chunk;
            if (woff < dpos) {
                NevaRemoteFileInfoV1 cur = { 0 };
                wst = sys_service_call(
                    tmp_file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&cur,
                    0, 0, sizeof(cur), NEVA_DEADLINE_INFINITE).status;
                if (wst != NEVA_STATUS_OK) break;
                expected_gen = cur.change_generation;
            }
        }
        if (wst == NEVA_STATUS_OK) {
            wst = sys_service_call(
                tmp_file, REMOTE_FILE_RPC_SYNC, 0, 0, 0, 0,
                NEVA_DEADLINE_INFINITE).status;
        }
    }
    if (max_wchunk > 0U) neva_secure_clear(g_io_mapping, max_wchunk);
    neva_secure_clear(updated_buf, dpos);
    if (tmp_file) (void)sys_handle_close(tmp_file);

    // Confirm /etc/shadow was not concurrently modified before atomic rename.
    if (wst == NEVA_STATUS_OK) {
        NevaRemoteFileInfoV1 cur_shadow = { 0 };
        wst = sys_service_call(
            file, REMOTE_FILE_RPC_QUERY, (uint64_t)(uintptr_t)&cur_shadow,
            0, 0, sizeof(cur_shadow), NEVA_DEADLINE_INFINITE).status;
        if (wst == NEVA_STATUS_OK
            && cur_shadow.change_generation != info.change_generation) {
            wst = NEVA_STATUS_STALE;
        }
    }
    (void)sys_handle_close(file);

    if (wst == NEVA_STATUS_OK) {
        // Release cached handle to the old /etc/shadow inode before replacing it.
        if (g_shadow_file) {
            (void)sys_handle_close(g_shadow_file);
            g_shadow_file = 0;
        }
        NevaDirectoryInfoV1 dinfo = { 0 };
        wst = sys_service_call(
            etc_dir, DIRECTORY_RPC_QUERY, (uint64_t)(uintptr_t)&dinfo,
            0, 0, sizeof(dinfo), NEVA_DEADLINE_INFINITE).status;
        if (wst == NEVA_STATUS_OK) {
            _Alignas(8) uint8_t rpayload[sizeof(NevaFsRenameV1)
                                         + sizeof(tmp_name)
                                         + sizeof(shadow_name)];
            NevaFsRenameV1* rreq = (NevaFsRenameV1*)rpayload;
            memset(rreq, 0, sizeof(*rreq));
            *rreq = (NevaFsRenameV1){
                .magic = NEVA_RENAME_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(*rreq),
                .source_name_offset = sizeof(*rreq),
                .source_name_length = tmp_len,
                .target_name_offset = (uint32_t)(sizeof(*rreq) + tmp_len),
                .target_name_length = shadow_len,
                .source_generation = dinfo.directory_generation,
                .target_generation = dinfo.directory_generation,
            };
            memcpy(rpayload + rreq->source_name_offset, tmp_name, tmp_len);
            memcpy(rpayload + rreq->target_name_offset, shadow_name, shadow_len);
            wst = sys_service_call(
                etc_dir, DIRECTORY_RPC_RENAME, (uint64_t)(uintptr_t)rpayload,
                0, 0, (uint32_t)(sizeof(*rreq) + tmp_len + shadow_len),
                NEVA_DEADLINE_INFINITE).status;
        }
    }

    if (wst != NEVA_STATUS_OK && tmp_created) {
        remove_etc_temp_file(etc_dir, tmp_name, tmp_len);
    }
    (void)sys_handle_close(etc_dir);
    if (wst == NEVA_STATUS_OK) {
        // Immediately invalidate shadow cache so password changes take effect
        // on the very next login without waiting for TTL expiry.
        g_shadow_cached = 0;
        g_shadow_generation = 0;
        g_shadow_checked_ms = 0;
    }
    return wst;
}

// ============================================================================
// Activation Worker Threads (0 Hz idle, per-thread IPC window call.arg0)
// ============================================================================

static void serve_activation_call(const NevaServiceInvocation* call,
                                  uint32_t kdf_done_event) {
    uint32_t binding = g_activation_binding;
    if (call->method == SERVICE_ACTIVATION_RPC_RESOLVE) {
        if (call->handle) (void)sys_handle_close(call->handle);
        if (call->second_handle) (void)sys_handle_close(call->second_handle);
        uint32_t duplicate = sys_handle_dup(
            g_endpoint, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        NevaStatus status = duplicate ? sys_service_reply(
            binding, call->invocation, NEVA_STATUS_OK, duplicate)
            : NEVA_STATUS_NO_MEMORY;
        if (duplicate && status != NEVA_STATUS_OK) {
            (void)sys_handle_close(duplicate);
        }
        return;
    }

    if (call->method == AUTH_CHANGE_PASSWORD) {
        if (call->handle) (void)sys_handle_close(call->handle);
        if (call->second_handle) (void)sys_handle_close(call->second_handle);
        if (call->payload_length < 5U
            || call->payload_length > AUTH_CHANGE_PASSWORD_MAX) {
            auth_audit_log(g_system, 1, "change_password", call->caller_pid,
                           call->caller_euid, "-", "invalid");
            (void)sys_service_reply(
                binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        // Copy payload out of per-thread IPC window and scrub immediately.
        char req_copy[AUTH_CHANGE_PASSWORD_MAX];
        uint32_t req_len = call->payload_length;
        char* win = (char*)(uintptr_t)call->arg0;
        memcpy(req_copy, win, req_len);
        neva_secure_clear(win, req_len);

        uint32_t ulen = 0;
        while (ulen < req_len && req_copy[ulen] != '\0') ulen++;
        uint32_t old_start = ulen + 1U;
        uint32_t old_len = 0;
        while (old_start + old_len < req_len
               && req_copy[old_start + old_len] != '\0') {
            old_len++;
        }
        uint32_t new_start = old_start + old_len + 1U;
        uint32_t new_len = 0;
        while (new_start + new_len < req_len
               && req_copy[new_start + new_len] != '\0') {
            new_len++;
        }

        NevaStatus reply = NEVA_STATUS_INVALID_ARGUMENT;
        int valid = ulen > 0 && ulen <= AUTH_MAX_USERNAME
            && old_start < req_len && old_len < 128U
            && new_start < req_len
            && new_start + new_len + 1U == req_len
            && valid_username_chars(req_copy, ulen)
            && valid_new_password(req_copy + new_start, new_len);

        if (valid) {
            const char* username = req_copy;
            const char* old_pw = req_copy + old_start;
            const char* new_pw = req_copy + new_start;
            uint32_t uhash = fnv1a_bytes(username, ulen);
            uint64_t now_ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);

            int locked_out = 0;
            int found = 0;
            int run_dummy = 0;
            AuthPasswdEntry pw_copy = { 0 };
            AuthShadowEntry sh_copy = { 0 };

            auth_lock();
            {
                int ok_p = ensure_passwd_cache_locked(g_filesystem_root, now_ms) == 0;
                int ok_s = ensure_shadow_cache_locked(g_filesystem_root, now_ms) == 0;
                const AuthPasswdEntry* pw = ok_p
                    ? lookup_passwd_locked(username, (uint8_t)ulen, uhash) : NULL;
                const AuthShadowEntry* sh = ok_s
                    ? lookup_shadow_locked(username, (uint8_t)ulen, uhash) : NULL;
                if (pw && sh) {
                    if (call->caller_euid != 0U
                        && lockout_is_blocked_locked(username, (uint8_t)ulen,
                                                     uhash, now_ms)) {
                        locked_out = 1;
                    } else {
                        pw_copy = *pw;
                        sh_copy = *sh;
                        found = 1;
                    }
                } else if (call->caller_euid != 0U) {
                    if (lockout_unknown_is_blocked_locked(now_ms)) {
                        locked_out = 1;
                    } else {
                        run_dummy = dummy_kdf_rate_allows_locked(now_ms);
                    }
                }
            }
            auth_unlock();

            if (locked_out) {
                auth_audit_log_ts(now_ms, 1, "change_password", call->caller_pid,
                                  call->caller_euid, username, "locked_out");
                reply = NEVA_STATUS_ACCESS_DENIED;
            } else if (!found) {
                if (call->caller_euid != 0U) {
                    if (run_dummy) {
                        AuthKdfJob job;
                        memset(&job, 0, sizeof(job));
                        job.op = AUTH_KDF_OP_DUMMY;
                        memcpy(job.password, old_pw, old_len);
                        job.pw_len = old_len;
                        job.done_event = kdf_done_event;
                        (void)run_kdf_job_offloaded(&job);
                        neva_secure_clear(&job, sizeof(job));
                    }
                    auth_lock();
                    lockout_record_unknown_failure_locked(now_ms);
                    auth_unlock();
                }
                auth_audit_log_ts(now_ms, 1, "change_password", call->caller_pid,
                                  call->caller_euid, username, "not_found");
                reply = call->caller_euid == 0U
                    ? NEVA_STATUS_NOT_FOUND : NEVA_STATUS_ACCESS_DENIED;
            } else {
                uint64_t today = (shadow_needs_today(&sh_copy) || 1)
                    ? current_epoch_days(g_system) : 0ULL;
                int authorized = 0;
                if (call->caller_euid == 0U) {
                    if (old_len == 0U) {
                        authorized = 1;
                    } else {
                        AuthKdfJob job;
                        memset(&job, 0, sizeof(job));
                        job.op = AUTH_KDF_OP_VERIFY;
                        memcpy(job.password, old_pw, old_len);
                        job.pw_len = old_len;
                        memcpy(job.hash, sh_copy.hash, sh_copy.hash_len);
                        job.hash_len = sh_copy.hash_len;
                        job.done_event = kdf_done_event;
                        int vrc = run_kdf_job_offloaded(&job);
                        neva_secure_clear(&job, sizeof(job));
                        if (vrc == 0) {
                            authorized = 1;
                        } else {
                            auth_audit_log_ts(now_ms, 1, "change_password",
                                              call->caller_pid, call->caller_euid,
                                              username, "bad_old_password");
                            reply = NEVA_STATUS_ACCESS_DENIED;
                        }
                    }
                } else if (pw_copy.uid != call->caller_euid || sh_copy.locked
                           || shadow_account_expired(&sh_copy, today)) {
                    auth_lock();
                    run_dummy = dummy_kdf_rate_allows_locked(now_ms);
                    auth_unlock();
                    if (run_dummy) {
                        AuthKdfJob job;
                        memset(&job, 0, sizeof(job));
                        job.op = AUTH_KDF_OP_DUMMY;
                        memcpy(job.password, old_pw, old_len);
                        job.pw_len = old_len;
                        job.done_event = kdf_done_event;
                        (void)run_kdf_job_offloaded(&job);
                        neva_secure_clear(&job, sizeof(job));
                    }
                    auth_lock();
                    lockout_record_failure_locked(username, (uint8_t)ulen,
                                                  uhash, now_ms);
                    auth_unlock();
                    auth_audit_log_ts(now_ms, 1, "change_password",
                                      call->caller_pid, call->caller_euid,
                                      username, "deny");
                    reply = NEVA_STATUS_ACCESS_DENIED;
                } else {
                    AuthKdfJob job;
                    memset(&job, 0, sizeof(job));
                    job.op = AUTH_KDF_OP_VERIFY;
                    memcpy(job.password, old_pw, old_len);
                    job.pw_len = old_len;
                    memcpy(job.hash, sh_copy.hash, sh_copy.hash_len);
                    job.hash_len = sh_copy.hash_len;
                    job.done_event = kdf_done_event;
                    int vrc = run_kdf_job_offloaded(&job);
                    neva_secure_clear(&job, sizeof(job));
                    if (vrc != 0) {
                        auth_lock();
                        lockout_record_failure_locked(username, (uint8_t)ulen,
                                                      uhash, now_ms);
                        auth_unlock();
                        auth_audit_log_ts(now_ms, 1, "change_password",
                                          call->caller_pid, call->caller_euid,
                                          username, "bad_old_password");
                        reply = NEVA_STATUS_ACCESS_DENIED;
                    } else if (shadow_password_too_young(&sh_copy, today)) {
                        auth_audit_log_ts(now_ms, 1, "change_password",
                                          call->caller_pid, call->caller_euid,
                                          username, "min_age");
                        reply = NEVA_STATUS_ACCESS_DENIED;
                    } else {
                        authorized = 1;
                    }
                }

                if (authorized) {
                    AuthKdfJob fjob;
                    memset(&fjob, 0, sizeof(fjob));
                    fjob.op = AUTH_KDF_OP_FORMAT;
                    memcpy(fjob.password, new_pw, new_len);
                    fjob.pw_len = new_len;
                    fjob.done_event = kdf_done_event;
                    if (fetch_salt_entropy(g_system, fjob.salt) < 0
                        || run_kdf_job_offloaded(&fjob) < 0) {
                        neva_secure_clear(&fjob, sizeof(fjob));
                        auth_audit_log_ts(now_ms, 1, "change_password",
                                          call->caller_pid, call->caller_euid,
                                          username, "entropy_fail");
                        reply = NEVA_STATUS_IO;
                    } else {
                        uint32_t wroot = g_shadow_write_root
                            ? g_shadow_write_root : g_filesystem_root;
                        auth_lock();
                        reply = update_shadow_password_locked(
                            wroot, username, fjob.result_hash, today);
                        if (reply == NEVA_STATUS_OK) {
                            lockout_record_success_locked(
                                username, (uint8_t)ulen, uhash);
                        }
                        auth_unlock();
                        neva_secure_clear(&fjob, sizeof(fjob));
                        if (reply == NEVA_STATUS_OK) {
                            auth_audit_log_ts(now_ms, 0, "change_password",
                                              call->caller_pid, call->caller_euid,
                                              username, "ok");
                        } else {
                            auth_audit_log_ts(now_ms, 1, "change_password",
                                              call->caller_pid, call->caller_euid,
                                              username,
                                              reply == NEVA_STATUS_ACCESS_DENIED
                                                  ? "readonly" : "write_fail");
                        }
                    }
                }
            }
            neva_secure_clear(&sh_copy, sizeof(sh_copy));
        } else {
            auth_audit_log(g_system, 1, "change_password", call->caller_pid,
                           call->caller_euid, "-", "malformed");
        }
        neva_secure_clear(req_copy, sizeof(req_copy));
        (void)sys_service_reply(binding, call->invocation,
                                (uint64_t)(int64_t)reply, 0);
        return;
    }

    if (call->method == AUTH_SWITCH_USER) {
        if (call->handle) (void)sys_handle_close(call->handle);
        if (call->second_handle) (void)sys_handle_close(call->second_handle);
        if (call->caller_euid != 0U || call->payload_length < 2U
            || call->payload_length > AUTH_MAX_USERNAME + 1U) {
            auth_audit_log(g_system, 1, "switch_user", call->caller_pid,
                           call->caller_euid, "-", "deny");
            (void)sys_service_reply(
                binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
            return;
        }
        char username[AUTH_MAX_USERNAME + 1U];
        const char* raw = (const char*)(uintptr_t)call->arg0;
        uint32_t ulen = call->payload_length - 1U;
        if (raw[ulen] != '\0' || !valid_username_chars(raw, ulen)) {
            auth_audit_log(g_system, 1, "switch_user", call->caller_pid,
                           call->caller_euid, "-", "invalid");
            (void)sys_service_reply(
                binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        memcpy(username, raw, ulen);
        username[ulen] = '\0';
        uint32_t uhash = fnv1a_bytes(username, ulen);
        uint64_t now_ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);

        int have_pw = 0;
        int have_sh = 0;
        AuthPasswdEntry pw_copy = { 0 };
        AuthShadowEntry sh_copy = { 0 };
        auth_lock();
        int ok_p = ensure_passwd_cache_locked(g_filesystem_root, now_ms) == 0;
        int ok_s = ensure_shadow_cache_locked(g_filesystem_root, now_ms) == 0;
        const AuthPasswdEntry* pw = ok_p
            ? lookup_passwd_locked(username, (uint8_t)ulen, uhash) : NULL;
        const AuthShadowEntry* sh = ok_s
            ? lookup_shadow_locked(username, (uint8_t)ulen, uhash) : NULL;
        if (pw) { pw_copy = *pw; have_pw = 1; }
        if (sh) { sh_copy = *sh; have_sh = 1; }
        auth_unlock();

        uint64_t today = (have_sh && shadow_needs_today(&sh_copy))
            ? current_epoch_days(g_system) : 0ULL;
        int expired = have_sh && shadow_account_expired(&sh_copy, today);
        neva_secure_clear(&sh_copy, sizeof(sh_copy));
        if (!have_pw || expired) {
            auth_audit_log_ts(now_ms, 1, "switch_user", call->caller_pid,
                              call->caller_euid, username,
                              have_pw ? "expired" : "not_found");
            (void)sys_service_reply(
                binding, call->invocation,
                (uint64_t)(int64_t)(have_pw ? NEVA_STATUS_ACCESS_DENIED
                                            : NEVA_STATUS_NOT_FOUND), 0);
            return;
        }
        uint32_t token = sys_credential_mint(
            g_authority, call->caller_pid, pw_copy.uid, pw_copy.gid);
        if (!token) {
            auth_audit_log_ts(now_ms, 1, "switch_user", call->caller_pid,
                              call->caller_euid, username, "mint_fail");
            (void)sys_service_reply(
                binding, call->invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        auth_audit_log_ts(now_ms, 0, "switch_user", call->caller_pid,
                          call->caller_euid, username, "ok");
        NevaStatus status = sys_service_reply(
            binding, call->invocation, NEVA_STATUS_OK, token);
        if (status != NEVA_STATUS_OK) (void)sys_handle_close(token);
        return;
    }

    if (call->method != AUTH_SESSION_AUTOLOGIN || call->payload_length != 0
        || !call->handle || call->second_handle != 0) {
        if (call->handle) (void)sys_handle_close(call->handle);
        if (call->second_handle) (void)sys_handle_close(call->second_handle);
        auth_audit_log(g_system, 1, "autologin", call->caller_pid,
                       call->caller_euid, "session", "deny");
        (void)sys_service_reply(
            binding, call->invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return;
    }

    int proof_ok = verify_autologin_proof(g_activation_port, call->handle);
    (void)sys_handle_close(call->handle);
    uint64_t now_ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);

    static const char session_user[] = "session";
    uint32_t shash = fnv1a_bytes(session_user, sizeof(session_user) - 1U);
    AuthPasswdEntry pw_copy = { 0 };
    int have_pw = 0;
    if (proof_ok) {
        auth_lock();
        if (ensure_passwd_cache_locked(g_filesystem_root, now_ms) == 0) {
            const AuthPasswdEntry* pw = lookup_passwd_locked(
                session_user, (uint8_t)(sizeof(session_user) - 1U), shash);
            if (pw) {
                pw_copy = *pw;
                have_pw = 1;
            }
        }
        auth_unlock();
    }
    uint32_t token = (have_pw && pw_copy.uid != 0)
        ? sys_credential_mint(g_authority, call->caller_pid,
                              pw_copy.uid, pw_copy.gid)
        : 0;
    if (!token) {
        auth_audit_log_ts(now_ms, 1, "autologin", call->caller_pid,
                          call->caller_euid, "session", "deny");
        (void)sys_service_reply(
            binding, call->invocation,
            (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED, 0);
        return;
    }
    auth_audit_log_ts(now_ms, 0, "autologin", call->caller_pid,
                      call->caller_euid, "session", "ok");
#if SILT_AUTHD_SELFTEST
    neva_log_ok("AUTH_CAPABILITY: autologin proof confined PASS");
#endif
    NevaStatus status = sys_service_reply(
        binding, call->invocation, NEVA_STATUS_OK, token);
    if (status != NEVA_STATUS_OK) (void)sys_handle_close(token);
}

static void activation_worker_thread(uint64_t arg) {
    uint32_t kdf_done_event = (uint32_t)arg;
    for (;;) {
        NevaServiceInvocation call = sys_service_recv(
            g_activation_binding, NEVA_DEADLINE_INFINITE);
        if (call.status != NEVA_STATUS_OK) continue;
        serve_activation_call(&call, kdf_done_event);
    }
}

// ============================================================================
// Main Thread: Blocking Legacy Login Server (0 Hz idle, owns USER_IPCBUF_BASE)
// ============================================================================

static void serve_legacy_login_blocking(uint32_t kdf_done_event) {
    IpcMessage message;
    uint32_t from_pid = sys_ipc_recv(&message);
    if ((int32_t)from_pid <= 0) return;

    if (message.handle != 0) (void)sys_handle_close(message.handle);
    if (message.method != AUTH_LOGIN || message.buf_len < 3U
        || message.buf_len > 160U) {
        auth_audit_log(g_system, 1, "login", message.from_pid, 0, "-", "invalid");
        sys_ipc_reply((uint64_t)-1, 0);
        return;
    }

    // Copy credentials out of USER_IPCBUF_BASE and scrub immediately before
    // any nested VFS service calls or KDF offload (SC-SEC-03).
    char req_copy[160];
    uint32_t req_len = message.buf_len;
    char* ipc_buf = (char*)(uintptr_t)USER_IPCBUF_BASE;
    memcpy(req_copy, ipc_buf, req_len);
    neva_secure_clear(ipc_buf, req_len);

    uint32_t username_length = 0;
    while (username_length < req_len && req_copy[username_length] != '\0') {
        username_length++;
    }
    uint32_t password_start = username_length + 1U;
    uint32_t password_length = 0;
    while (password_start + password_length < req_len
           && req_copy[password_start + password_length] != '\0') {
        password_length++;
    }

    uint32_t token = 0;
    int valid_req = username_length > 0 && username_length <= AUTH_MAX_USERNAME
        && password_start < req_len
        && password_start + password_length + 1U == req_len
        && password_length < 128U
        && valid_username_chars(req_copy, username_length);

    if (valid_req) {
        const char* username = req_copy;
        const char* password = req_copy + password_start;
        uint32_t uhash = fnv1a_bytes(username, username_length);
        uint64_t now_ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);

        int locked_out = 0;
        int ok_both = 0;
        int have_pw = 0;
        int have_sh = 0;
        AuthPasswdEntry pw_copy = { 0 };
        AuthShadowEntry sh_copy = { 0 };

        auth_lock();
        {
            int ok_p = ensure_passwd_cache_locked(g_filesystem_root, now_ms) == 0;
            int ok_s = ensure_shadow_cache_locked(g_filesystem_root, now_ms) == 0;
            ok_both = ok_p && ok_s;
            const AuthPasswdEntry* pw = ok_p
                ? lookup_passwd_locked(username, (uint8_t)username_length, uhash)
                : NULL;
            const AuthShadowEntry* sh = ok_s
                ? lookup_shadow_locked(username, (uint8_t)username_length, uhash)
                : NULL;
            if (pw && sh) {
                if (lockout_is_blocked_locked(username, (uint8_t)username_length,
                                              uhash, now_ms)) {
                    locked_out = 1;
                } else {
                    pw_copy = *pw;
                    sh_copy = *sh;
                    have_pw = 1;
                    have_sh = 1;
                }
            } else {
                if (lockout_unknown_is_blocked_locked(now_ms)) {
                    locked_out = 1;
                } else {
                    if (pw) { pw_copy = *pw; have_pw = 1; }
                    if (sh) { sh_copy = *sh; have_sh = 1; }
                }
            }
        }
        auth_unlock();

        if (locked_out) {
            auth_audit_log_ts(now_ms, 1, "login", message.from_pid, 0,
                              username, "locked_out");
        } else {
#if SILT_AUTHD_SELFTEST
            if (ok_both) {
                neva_log_ok("AUTH_ACCOUNT_CONSUMER: remote login path PASS");
            }
#else
            (void)ok_both;
#endif
            uint64_t today = (have_sh && shadow_needs_today(&sh_copy))
                ? current_epoch_days(g_system) : 0ULL;
            if (!have_pw || !have_sh || sh_copy.locked
                || shadow_account_expired(&sh_copy, today)
                || shadow_password_expired(&sh_copy, today)) {
                auth_lock();
                int run_dummy = dummy_kdf_rate_allows_locked(now_ms);
                auth_unlock();
                if (run_dummy) {
                    AuthKdfJob job;
                    memset(&job, 0, sizeof(job));
                    job.op = AUTH_KDF_OP_DUMMY;
                    memcpy(job.password, password, password_length);
                    job.pw_len = password_length;
                    job.done_event = kdf_done_event;
                    (void)run_kdf_job_offloaded(&job);
                    neva_secure_clear(&job, sizeof(job));
                }
                auth_lock();
                if (have_pw && have_sh) {
                    lockout_record_failure_locked(username,
                                                  (uint8_t)username_length,
                                                  uhash, now_ms);
                } else {
                    lockout_record_unknown_failure_locked(now_ms);
                }
                auth_unlock();
                auth_audit_log_ts(now_ms, 1, "login", message.from_pid,
                                  have_pw ? pw_copy.uid : 0U, username,
                                  (!have_pw || !have_sh) ? "unknown_user"
                                      : sh_copy.locked ? "account_locked"
                                      : shadow_account_expired(&sh_copy, today)
                                            ? "expired"
                                      : shadow_password_must_change(&sh_copy)
                                            ? "must_change"
                                            : "expired");
            } else {
                AuthKdfJob job;
                memset(&job, 0, sizeof(job));
                job.op = AUTH_KDF_OP_VERIFY;
                memcpy(job.password, password, password_length);
                job.pw_len = password_length;
                memcpy(job.hash, sh_copy.hash, sh_copy.hash_len);
                job.hash_len = sh_copy.hash_len;
                job.done_event = kdf_done_event;
                int vrc = run_kdf_job_offloaded(&job);
                neva_secure_clear(&job, sizeof(job));
                if (vrc == 0) {
                    token = sys_credential_mint(
                        g_authority, message.from_pid,
                        pw_copy.uid, pw_copy.gid);
                    if (token) {
                        auth_lock();
                        lockout_record_success_locked(
                            username, (uint8_t)username_length, uhash);
                        auth_unlock();
                        auth_audit_log_ts(now_ms, 0, "login", message.from_pid,
                                          pw_copy.uid, username, "ok");
                    } else {
                        auth_audit_log_ts(now_ms, 1, "login", message.from_pid,
                                          pw_copy.uid, username, "mint_fail");
                    }
                } else {
                    auth_lock();
                    lockout_record_failure_locked(
                        username, (uint8_t)username_length, uhash, now_ms);
                    auth_unlock();
                    auth_audit_log_ts(now_ms, 1, "login", message.from_pid,
                                      pw_copy.uid, username, "bad_password");
                }
            }
        }
        neva_secure_clear(&sh_copy, sizeof(sh_copy));
    } else {
        auth_audit_log(g_system, 1, "login", message.from_pid, 0, "-", "malformed");
    }

    neva_secure_clear(req_copy, sizeof(req_copy));
    if (token == 0) {
        sys_ipc_reply((uint64_t)-1, 0);
    } else {
        sys_ipc_reply(0, token);
        (void)sys_handle_close(token);
    }
}

static uint32_t bind_activation_port(uint32_t activation_port) {
    uint32_t domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!activation_port || !domain) return NEVA_INVALID_HANDLE;
    NevaServicePortInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            activation_port, SERVICE_PORT_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    // Counting event (max 32, matching port inflight_limit) wakes multiple
    // activation worker threads on concurrent bursts without lost wakeups.
    int64_t ev = sys_event_create(0, 32);
    if (ev <= 0 || ev > UINT32_MAX) return NEVA_INVALID_HANDLE;
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
        .receive_event_handle = (uint32_t)ev,
    };
    int64_t binding = (int64_t)sys_rpc(
        activation_port, SERVICE_PORT_RPC_BIND,
        (uint64_t)(uintptr_t)&bind, sizeof(bind));
    (void)sys_handle_close((uint32_t)ev);
    return binding > 0 && binding <= UINT32_MAX ? (uint32_t)binding
                                                : NEVA_INVALID_HANDLE;
}

static int spawn_thread(void (*entry)(uint64_t), uint8_t* stack,
                        size_t stack_size, uint64_t arg) {
    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .entry = (uint64_t)(uintptr_t)entry,
        .stack = (uint64_t)(uintptr_t)(stack + stack_size),
        .arg = arg,
    };
    return sys_thread_create(&req) > 0 ? 0 : -1;
}

void main(void) {
    g_authority = startup_handle("authority", 0);
    g_system = startup_handle("system", 0);
    g_activation_port = startup_handle(
        "activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    g_endpoint = sys_ipc_endpoint_create();
    if (g_endpoint == 0 || g_system == 0 || g_activation_port == 0) {
        neva_log_err("authd: activation binding failed");
        sys_exit(1);
    }

    g_filesystem_root = startup_handle(
        "fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    if (g_filesystem_root == 0 || g_authority == 0) {
        neva_log_err("authd: account view missing");
        sys_exit(1);
    }
    if (init_io_shm() < 0) {
        neva_log_err("authd: SHM init failed");
        sys_exit(1);
    }

    int64_t alock = sys_event_create(1, 1);
    int64_t klock = sys_event_create(1, 1);
    int64_t kpend = sys_event_create(0, AUTH_KDF_QUEUE_CAP);
    int64_t main_done = sys_event_create(0, 1);
    if (alock <= 0 || klock <= 0 || kpend <= 0 || main_done <= 0) {
        neva_log_err("authd: sync init failed");
        sys_exit(1);
    }
    g_auth_lock = (uint32_t)alock;
    g_kdf_lock = (uint32_t)klock;
    g_kdf_pending_event = (uint32_t)kpend;

    uint64_t boot_now_ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);
    if (verify_account_view(g_filesystem_root, boot_now_ms) < 0) {
        neva_log_err("AUTH_ACCOUNT_VIEW: FAIL");
        sys_exit(1);
    }
    neva_log_ok("AUTH_ACCOUNT_VIEW: read-only isolation PASS");

    g_activation_binding = bind_activation_port(g_activation_port);
    if (g_activation_binding == 0) {
        neva_log_err("authd: activation binding failed");
        sys_exit(1);
    }

    g_shadow_write_root = startup_handle(
        "shadow.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);

    // Spawn dedicated KDF worker thread (16 KiB stack) and 2 activation worker
    // threads (12 KiB stack each, each with its own per-thread IPC window and
    // private KDF completion event).
    _Alignas(16) static uint8_t kdf_stack[16384];
    _Alignas(16) static uint8_t act_stacks[AUTH_ACTIVATION_WORKERS][12288];
    _Alignas(16) static uint8_t wd_stack[4096];

    if (spawn_thread(kdf_worker_thread, kdf_stack, sizeof(kdf_stack), 0) < 0) {
        neva_log_err("authd: KDF worker failed");
        sys_exit(1);
    }
    for (uint32_t i = 0; i < AUTH_ACTIVATION_WORKERS; i++) {
        int64_t done_ev = sys_event_create(0, 1);
        if (done_ev <= 0
            || spawn_thread(activation_worker_thread, act_stacks[i],
                            sizeof(act_stacks[i]), (uint64_t)done_ev) < 0) {
            neva_log_err("authd: activation worker failed");
            sys_exit(1);
        }
    }

    neva_log_ok("authd: ready");
    notify_ready();

    if (spawn_thread(watchdog_thread, wd_stack, sizeof(wd_stack), 0) < 0) {
        neva_log_err("authd: watchdog thread failed");
        sys_exit(1);
    }

    // Main thread blocks purely event-driven on legacy AUTH_LOGIN IPC (0 Hz idle).
    for (;;) {
        serve_legacy_login_blocking((uint32_t)main_done);
    }
}
