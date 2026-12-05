#pragma once

#include_next <uchar.h>
#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

static inline int c32issep(char32_t c) { return c == ' ' || c == '\t'; }
static inline int c32isblank(char32_t c) { return c == ' ' || c == '\t'; }
static inline int c32isspace(char32_t c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}
static inline int c32isalpha(char32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
static inline int c32isdigit(char32_t c) { return c >= '0' && c <= '9'; }
static inline int c32isalnum(char32_t c) { return c32isalpha(c) || c32isdigit(c); }
static inline char32_t c32tolower(char32_t c) {
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}
static inline char32_t c32toupper(char32_t c) {
    return (c >= 'a' && c <= 'z') ? c - ('a' - 'A') : c;
}
static inline int c32width(char32_t c) {
    if (c == 0) return 0;
    if (c >= 0x20U && c < 0x7fU) return 1;
    return -1;
}

static inline int c32isprint(char32_t c) {
    return c >= 0x20U && c < 0x7fU;
}
