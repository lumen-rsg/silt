#pragma once

#include <stddef.h>
#include <string.h>

enum {
    MBSW_REJECT_INVALID = 1,
    MBSW_REJECT_UNPRINTABLE = 2,
};

#define mbswidth(s, f) gnu_mbswidth((s), (f))

static inline int gnu_mbswidth(const char* s, int flags) {
    (void)flags;
    return (int)strlen(s);
}

static inline int mbsnwidth(const char* s, size_t n, int flags) {
    (void)s; (void)flags;
    return (int)n;
}
