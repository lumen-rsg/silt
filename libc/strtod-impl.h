#pragma once

#include <errno.h>
#include <stddef.h>

static int silt_ascii_ci_prefix(const char* text, const char* prefix, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char a = text[i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (a != prefix[i]) return 0;
    }
    return 1;
}

static double silt_strtod_impl(const char* string, char** end) {
    const char* cursor = string;
    while (*cursor == ' ' || (*cursor >= '\t' && *cursor <= '\r')) cursor++;
    int negative = *cursor == '-';
    if (*cursor == '+' || *cursor == '-') cursor++;

    if (silt_ascii_ci_prefix(cursor, "infinity", 8)) {
        cursor += 8;
        if (end) *end = (char*)cursor;
        return negative ? -__builtin_inf() : __builtin_inf();
    }
    if (silt_ascii_ci_prefix(cursor, "inf", 3)) {
        cursor += 3;
        if (end) *end = (char*)cursor;
        return negative ? -__builtin_inf() : __builtin_inf();
    }
    if (silt_ascii_ci_prefix(cursor, "nan", 3)) {
        cursor += 3;
        if (*cursor == '(') {
            const char* p = cursor + 1;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z')
                   || (*p >= 'A' && *p <= 'Z') || *p == '_') p++;
            if (*p == ')') cursor = p + 1;
        }
        if (end) *end = (char*)cursor;
        return negative ? -__builtin_nan("") : __builtin_nan("");
    }

    double value = 0.0;
    int digits = 0;
    int nonzero = 0;
    while (*cursor >= '0' && *cursor <= '9') {
        int d = *cursor++ - '0';
        if (d) nonzero = 1;
        value = value * 10.0 + (double)d;
        digits++;
    }
    if (*cursor == '.') {
        cursor++;
        double place = 0.1;
        while (*cursor >= '0' && *cursor <= '9') {
            int d = *cursor++ - '0';
            if (d) nonzero = 1;
            value += (double)d * place;
            place *= 0.1;
            digits++;
        }
    }
    if (!digits) {
        if (end) *end = (char*)string;
        return 0.0;
    }

    long exp10 = 0;
    if (*cursor == 'e' || *cursor == 'E') {
        const char* exp_start = cursor++;
        int exp_neg = *cursor == '-';
        if (*cursor == '+' || *cursor == '-') cursor++;
        int exp_digits = 0;
        while (*cursor >= '0' && *cursor <= '9') {
            if (exp10 < 1000000L) exp10 = exp10 * 10L + (*cursor - '0');
            cursor++;
            exp_digits++;
        }
        if (!exp_digits) {
            cursor = exp_start;
            exp10 = 0;
        } else if (exp_neg) {
            exp10 = -exp10;
        }
    }

    if (end) *end = (char*)cursor;
    if (nonzero && exp10 > 0) {
        for (long i = 0; i < exp10; i++) {
            value *= 10.0;
            if (__builtin_isinf(value)) {
                errno = ERANGE;
                return negative ? -__builtin_huge_val() : __builtin_huge_val();
            }
        }
    } else if (nonzero && exp10 < 0) {
        for (long i = 0; i < -exp10; i++) {
            value *= 0.1;
            if (value == 0.0) {
                errno = ERANGE;
                return negative ? -0.0 : 0.0;
            }
        }
    }
    if (__builtin_isinf(value)) {
        errno = ERANGE;
        return negative ? -__builtin_huge_val() : __builtin_huge_val();
    }
    return negative ? -value : value;
}
