#include "initd_app_internal.h"

#define INITD_LOG_TAG_OK   "[\033[1;32m  OK  \033[0m]  ::  "
#define INITD_LOG_TAG_WARN "[\033[1;33m WARN \033[0m]  ::  "
#define INITD_LOG_TAG_ERR  "[\033[1;31m ERR! \033[0m]  ::  "
#define INITD_LOG_TAG_INFO "[\033[1;36m INFO \033[0m]  ::  "

static const char* initd_log_tag(int level) {
    if (level == INITD_LOG_ERR) return INITD_LOG_TAG_ERR;
    if (level == INITD_LOG_WARN) return INITD_LOG_TAG_WARN;
    if (level == INITD_LOG_INFO) return INITD_LOG_TAG_INFO;
    return INITD_LOG_TAG_OK;
}

static size_t initd_append_str(char* buf, size_t cap, size_t pos, const char* s) {
    if (!s) return pos;
    for (size_t i = 0; s[i] && pos + 2U < cap; i++) {
        buf[pos++] = s[i];
    }
    return pos;
}

static size_t initd_append_u64(char* buf, size_t cap, size_t pos, uint64_t val) {
    char tmp[24];
    size_t tpos = 0;
    if (val == 0) {
        tmp[tpos++] = '0';
    } else {
        while (val > 0 && tpos < sizeof(tmp)) {
            tmp[tpos++] = (char)('0' + (val % 10U));
            val /= 10U;
        }
    }
    while (tpos > 0 && pos + 2U < cap) {
        buf[pos++] = tmp[--tpos];
    }
    return pos;
}

static size_t initd_append_i64(char* buf, size_t cap, size_t pos, int64_t val) {
    uint64_t mag = (uint64_t)val;
    if (val < 0 && pos + 2U < cap) {
        buf[pos++] = '-';
        mag = (uint64_t)(-(val + 1)) + 1U;
    }
    return initd_append_u64(buf, cap, pos, mag);
}

void initd_log_emit(int level, const char* msg) {
    char buf[256];
    size_t pos = 0;
    pos = initd_append_str(buf, sizeof(buf), pos, initd_log_tag(level));
    pos = initd_append_str(buf, sizeof(buf), pos, msg);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void initd_log_kv(int level, const char* key, const char* val) {
    char buf[256];
    size_t pos = 0;
    pos = initd_append_str(buf, sizeof(buf), pos, initd_log_tag(level));
    pos = initd_append_str(buf, sizeof(buf), pos, key);
    pos = initd_append_str(buf, sizeof(buf), pos, val);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void initd_log_u64(int level, const char* prefix, uint64_t val) {
    char buf[256];
    size_t pos = 0;
    pos = initd_append_str(buf, sizeof(buf), pos, initd_log_tag(level));
    pos = initd_append_str(buf, sizeof(buf), pos, prefix);
    pos = initd_append_u64(buf, sizeof(buf), pos, val);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void initd_log_kv_i64(int level, const char* k1, const char* v1,
                      const char* k2, int64_t v2) {
    char buf[256];
    size_t pos = 0;
    pos = initd_append_str(buf, sizeof(buf), pos, initd_log_tag(level));
    pos = initd_append_str(buf, sizeof(buf), pos, k1);
    pos = initd_append_str(buf, sizeof(buf), pos, v1);
    pos = initd_append_str(buf, sizeof(buf), pos, k2);
    pos = initd_append_i64(buf, sizeof(buf), pos, v2);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void initd_log_terminal_action(uint16_t unit_num, uint64_t action,
                                 uint64_t result) {
    char buf[256];
    size_t pos = 0;
    pos = initd_append_str(buf, sizeof(buf), pos, initd_log_tag(INITD_LOG_WARN));
    pos = initd_append_str(buf, sizeof(buf), pos, "initd: terminal action unit=");
    pos = initd_append_u64(buf, sizeof(buf), pos, unit_num);
    pos = initd_append_str(buf, sizeof(buf), pos, " action=");
    pos = initd_append_u64(buf, sizeof(buf), pos, action);
    pos = initd_append_str(buf, sizeof(buf), pos, " result=");
    pos = initd_append_u64(buf, sizeof(buf), pos, result);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    neva_print(buf);
}

void initd_log_ok(const char* msg) {
    initd_log_emit(INITD_LOG_OK, msg);
}

void initd_log_warn(const char* msg) {
    initd_log_emit(INITD_LOG_WARN, msg);
}

void initd_log_err(const char* msg) {
    initd_log_emit(INITD_LOG_ERR, msg);
}

void initd_log_info(const char* msg) {
    initd_log_emit(INITD_LOG_INFO, msg);
}
