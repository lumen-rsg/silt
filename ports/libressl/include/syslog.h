#pragma once

#include <stdarg.h>

#define LOG_CONS   0x02
#define LOG_ERR    3
#define LOG_INFO   6
#define LOG_USER   (1 << 3)
#define LOG_LOCAL2 (18 << 3)

struct syslog_data {
    int log_stat;
    const char* log_tag;
    int log_fac;
    int log_mask;
};

#define SYSLOG_DATA_INIT {0, (const char*)0, LOG_USER, 0xff}

static inline void syslog_r(int pri, struct syslog_data* data, const char* fmt, ...) {
    (void)pri;
    (void)data;
    (void)fmt;
}

static inline void vsyslog_r(int pri, struct syslog_data* data, const char* fmt, va_list ap) {
    (void)pri;
    (void)data;
    (void)fmt;
    (void)ap;
}

static inline void syslog(int pri, const char* fmt, ...) {
    (void)pri;
    (void)fmt;
}

static inline void openlog(const char* ident, int option, int facility) {
    (void)ident;
    (void)option;
    (void)facility;
}

static inline void closelog(void) {
}
