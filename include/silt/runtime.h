#pragma once

#include "libneva.h"

#include <pwd.h>
#include <string.h>
#include <unistd.h>

static inline void silt_app_putc(char value) {
    (void)write(STDOUT_FILENO, &value, 1);
}

static inline void silt_app_print(const char* value) {
    if (value) (void)write(STDOUT_FILENO, value, strlen(value));
}

static inline void silt_app_println(const char* value) {
    if (!value) {
        silt_app_putc('\n');
        return;
    }
    size_t len = strlen(value);
    if (len < 256U) {
        char buf[256];
        memcpy(buf, value, len);
        buf[len] = '\n';
        (void)write(STDOUT_FILENO, buf, len + 1U);
        return;
    }
    (void)write(STDOUT_FILENO, value, len);
    silt_app_putc('\n');
}

static inline void silt_app_print_int(uint64_t value) {
    char buf[21];
    size_t pos = sizeof(buf);
    do {
        buf[--pos] = (char)('0' + (value % 10U));
        value /= 10U;
    } while (value && pos > 0);
    (void)write(STDOUT_FILENO, buf + pos, sizeof(buf) - pos);
}

#define neva_putc silt_app_putc
#define neva_print silt_app_print
#define neva_println silt_app_println
#define neva_print_int silt_app_print_int

static inline uint32_t silt_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    return neva_startup_find(name, &record) == NEVA_STATUS_OK
            && (type == 0 || record.object_type == type)
        ? record.handle : NEVA_INVALID_HANDLE;
}

static inline int silt_username(uint16_t uid, char* output,
                                uint32_t capacity) {
    struct passwd* pw = getpwuid((uid_t)uid);
    const char* name = (pw && pw->pw_name && pw->pw_name[0]) ? pw->pw_name : NULL;
    if (!name) {
        if (uid == 0) name = "root";
        else if (uid == 1000) name = "session";
    }
    if (!name || capacity <= strlen(name)) return -1;
    memcpy(output, name, strlen(name) + 1U);
    return 0;
}
