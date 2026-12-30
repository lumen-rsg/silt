#include "libneva.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

static struct syslog_data g_syslog_state = SYSLOG_DATA_INIT;

static const char* syslog_level_name(int priority) {
    switch (LOG_PRI(priority)) {
    case LOG_EMERG:   return "EMERG";
    case LOG_ALERT:   return "ALERT";
    case LOG_CRIT:    return "CRIT";
    case LOG_ERR:     return "ERR";
    case LOG_WARNING: return "WARN";
    case LOG_NOTICE:  return "NOTICE";
    case LOG_INFO:    return "INFO";
    default:          return "DEBUG";
    }
}

void openlog(const char* ident, int option, int facility) {
    g_syslog_state.log_tag = ident;
    g_syslog_state.log_stat = option;
    g_syslog_state.log_fac = facility ? facility : LOG_USER;
}

void vsyslog_r(int priority, struct syslog_data* data, const char* format, va_list ap) {
    if (!format) return;
    struct syslog_data* st = data ? data : &g_syslog_state;
    const char* tag = (st->log_tag && st->log_tag[0]) ? st->log_tag : "silt";
    char msg[384];
    int msg_len = vsnprintf(msg, sizeof(msg), format, ap);
    if (msg_len < 0) return;

    char line[512];
    int n = 0;
    if (st->log_stat & LOG_PID) {
        n = snprintf(line, sizeof(line), "<%s> %s[%ld]: %s\n",
                     syslog_level_name(priority), tag, (long)getpid(), msg);
    } else {
        n = snprintf(line, sizeof(line), "<%s> %s: %s\n",
                     syslog_level_name(priority), tag, msg);
    }
    if (n <= 0) return;
    size_t out_len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1U;
    if (out_len > 0 && line[out_len - 1U] != '\n') line[out_len - 1U] = '\n';
    line[out_len] = '\0';

    if ((st->log_stat & LOG_PERROR) != 0) {
        (void)write(STDERR_FILENO, line, out_len);
    }
    NevaStartupHandleV1 console;
    if (neva_startup_find("console", &console) == NEVA_STATUS_OK && console.handle) {
        (void)sys_rpc(console.handle, CONSOLE_RPC_PRINT,
                      (uint64_t)(uintptr_t)line, 0);
    } else if ((st->log_stat & LOG_PERROR) == 0) {
        (void)write(STDERR_FILENO, line, out_len);
    }
}

void vsyslog(int priority, const char* format, va_list ap) {
    vsyslog_r(priority, &g_syslog_state, format, ap);
}

void syslog(int priority, const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    vsyslog(priority, format, ap);
    va_end(ap);
}

void closelog(void) {
    g_syslog_state.log_tag = NULL;
    g_syslog_state.log_stat = 0;
    g_syslog_state.log_fac = LOG_USER;
}

void syslog_r(int priority, struct syslog_data* data, const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    vsyslog_r(priority, data, format, ap);
    va_end(ap);
}
