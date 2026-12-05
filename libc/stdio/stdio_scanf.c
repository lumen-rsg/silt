#include "stdio_internal.h"

int fscanf(FILE* stream, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int assigned = 0;
    int ch = fgetc(stream);
    while (*format) {
        if (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') {
            while (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') format++;
            while (ch != -1 && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) ch = fgetc(stream);
            continue;
        }
        if (*format != '%') {
            if (ch != (unsigned char)*format) break;
            ch = fgetc(stream);
            format++;
            continue;
        }
        format++;
        int is_long = 0;
        while (*format == 'l') {
            is_long++;
            format++;
        }
        if (*format == 'u' || *format == 'd' || *format == 'x' || *format == 'o') {
            char spec = *format++;
            int base = spec == 'x' ? 16 : (spec == 'o' ? 8 : 10);
            while (ch != -1 && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) ch = fgetc(stream);
            if (ch == -1) {
                if (assigned == 0) assigned = -1;
                break;
            }
            char numbuf[64];
            size_t len = 0;
            if ((ch == '-' || ch == '+') && spec == 'd' && len + 1U < sizeof(numbuf)) {
                numbuf[len++] = (char)ch;
                ch = fgetc(stream);
            }
            while (ch != -1 && len + 1U < sizeof(numbuf)) {
                int valid = (ch >= '0' && ch <= '9')
                    || (base == 16 && ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')));
                if (!valid || (base == 8 && ch > '7')) break;
                numbuf[len++] = (char)ch;
                ch = fgetc(stream);
            }
            if (len == 0 || (len == 1 && (numbuf[0] == '-' || numbuf[0] == '+'))) break;
            numbuf[len] = '\0';
            if (spec == 'd') {
                long long v = strtoll(numbuf, NULL, base);
                if (is_long >= 2) *va_arg(args, long long*) = v;
                else if (is_long == 1) *va_arg(args, long*) = (long)v;
                else *va_arg(args, int*) = (int)v;
            } else {
                unsigned long long v = strtoull(numbuf, NULL, base);
                if (is_long >= 2) *va_arg(args, unsigned long long*) = v;
                else if (is_long == 1) *va_arg(args, unsigned long*) = (unsigned long)v;
                else *va_arg(args, unsigned int*) = (unsigned int)v;
            }
            assigned++;
        } else {
            break;
        }
    }
    if (ch != -1) ungetc(ch, stream);
    va_end(args);
    return assigned;
}

static int scan_in_set(unsigned char ch, const char* pat, size_t pat_len, int negate) {
    int match = 0;
    for (size_t i = 0; i < pat_len; i++) {
        if (i + 2U < pat_len && pat[i + 1U] == '-') {
            unsigned char lo = (unsigned char)pat[i];
            unsigned char hi = (unsigned char)pat[i + 2U];
            if (ch >= lo && ch <= hi) match = 1;
            i += 2U;
        } else if (ch == (unsigned char)pat[i]) {
            match = 1;
        }
    }
    return negate ? !match : match;
}

int sscanf(const char* input, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const char* cursor = input;
    int assigned = 0;
    while (*format) {
        if (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') {
            while (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') format++;
            while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r') cursor++;
            continue;
        }
        if (*format != '%') {
            if (*cursor != *format) break;
            cursor++;
            format++;
            continue;
        }
        format++;
        if (*format == '%') {
            if (*cursor != '%') break;
            cursor++;
            format++;
            continue;
        }
        int suppress = 0;
        if (*format == '*') {
            suppress = 1;
            format++;
        }
        size_t width = 0;
        while (*format >= '0' && *format <= '9') {
            width = width * 10U + (size_t)(*format - '0');
            format++;
        }
        int is_long = 0;
        while (*format == 'l') {
            is_long++;
            format++;
        }
        if (*format == 'n') {
            format++;
            if (!suppress) *va_arg(args, int*) = (int)(cursor - input);
            continue;
        }
        if (*format == 'c') {
            format++;
            size_t count = width ? width : 1U;
            char* dst = suppress ? NULL : va_arg(args, char*);
            size_t i = 0;
            while (i < count && *cursor) {
                if (dst) dst[i] = *cursor;
                cursor++;
                i++;
            }
            if (i < count) {
                if (assigned == 0 && !*cursor) assigned = -1;
                break;
            }
            if (!suppress) assigned++;
            continue;
        }
        if (*format == '[') {
            format++;
            int negate = 0;
            if (*format == '^') {
                negate = 1;
                format++;
            }
            const char* pat = format;
            if (*format == ']') format++;
            while (*format && *format != ']') format++;
            if (*format != ']') break;
            size_t pat_len = (size_t)(format - pat);
            format++;
            if (!*cursor) {
                if (assigned == 0) assigned = -1;
                break;
            }
            char* dst = suppress ? NULL : va_arg(args, char*);
            size_t len = 0;
            while (*cursor && (width == 0 || len < width)
                   && scan_in_set((unsigned char)*cursor, pat, pat_len, negate)) {
                if (dst) dst[len] = *cursor;
                cursor++;
                len++;
            }
            if (len == 0) break;
            if (dst) dst[len] = '\0';
            if (!suppress) assigned++;
            continue;
        }
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r') cursor++;
        if (!*cursor) {
            if (assigned == 0) assigned = -1;
            break;
        }
        if (*format == 's') {
            format++;
            char* dst = suppress ? NULL : va_arg(args, char*);
            size_t len = 0;
            while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\n' && *cursor != '\r'
                   && (width == 0 || len < width)) {
                if (dst) dst[len] = *cursor;
                cursor++;
                len++;
            }
            if (len == 0) break;
            if (dst) dst[len] = '\0';
            if (!suppress) assigned++;
            continue;
        }
        if (*format == 'd' || *format == 'i' || *format == 'u' || *format == 'x' || *format == 'X' || *format == 'o') {
            char spec = *format++;
            int base = (spec == 'x' || spec == 'X') ? 16 : (spec == 'o' ? 8 : (spec == 'i' ? 0 : 10));
            char numbuf[64];
            size_t len = 0;
            if ((*cursor == '-' || *cursor == '+') && (width == 0 || len < width) && len + 1U < sizeof(numbuf)) {
                numbuf[len++] = *cursor++;
            }
            while (*cursor && (width == 0 || len < width) && len + 1U < sizeof(numbuf)) {
                char c = *cursor;
                int valid = (c >= '0' && c <= '9')
                    || ((base == 16 || base == 0) && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == 'x' || c == 'X'));
                if (!valid) break;
                numbuf[len++] = c;
                cursor++;
            }
            if (len == 0 || (len == 1 && (numbuf[0] == '-' || numbuf[0] == '+'))) break;
            numbuf[len] = '\0';
            if (!suppress) {
                if (spec == 'd' || spec == 'i') {
                    long long v = strtoll(numbuf, NULL, base);
                    if (is_long >= 2) *va_arg(args, long long*) = v;
                    else if (is_long == 1) *va_arg(args, long*) = (long)v;
                    else *va_arg(args, int*) = (int)v;
                } else {
                    unsigned long long v = strtoull(numbuf, NULL, base);
                    if (is_long >= 2) *va_arg(args, unsigned long long*) = v;
                    else if (is_long == 1) *va_arg(args, unsigned long*) = (unsigned long)v;
                    else *va_arg(args, unsigned int*) = (unsigned int)v;
                }
                assigned++;
            }
            continue;
        }
        break;
    }
    va_end(args);
    return assigned;
}
