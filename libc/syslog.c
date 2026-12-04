#include <stdarg.h>
#include <syslog.h>

void openlog(const char* ident, int option, int facility) {
    (void)ident;
    (void)option;
    (void)facility;
}

void vsyslog(int priority, const char* format, va_list ap) {
    (void)priority;
    (void)format;
    (void)ap;
}

void syslog(int priority, const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    vsyslog(priority, format, ap);
    va_end(ap);
}

void closelog(void) {
}

void vsyslog_r(int priority, struct syslog_data* data, const char* format, va_list ap) {
    (void)priority;
    (void)data;
    (void)format;
    (void)ap;
}

void syslog_r(int priority, struct syslog_data* data, const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    vsyslog_r(priority, data, format, ap);
    va_end(ap);
}
