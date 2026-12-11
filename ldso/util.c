#include "ldso_internal.h"

#ifndef LDSO_HOST_TEST
#include "libneva.h"
#endif

size_t ld_strlen(const char* s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

int ld_strcmp(const char* a, const char* b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int ld_strncmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}

typedef uint64_t __attribute__((__may_alias__)) U64Alias;

void* ld_memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (n >= 16U && ((((uintptr_t)d ^ (uintptr_t)s) & 7U) == 0U)) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = *s++;
            n--;
        }
        U64Alias* dw = (U64Alias*)(uintptr_t)d;
        const U64Alias* sw = (const U64Alias*)(uintptr_t)s;
        while (n >= 32U) {
            dw[0] = sw[0];
            dw[1] = sw[1];
            dw[2] = sw[2];
            dw[3] = sw[3];
            dw += 4;
            sw += 4;
            n -= 32U;
        }
        while (n >= 8U) {
            *dw++ = *sw++;
            n -= 8U;
        }
        d = (uint8_t*)dw;
        s = (const uint8_t*)sw;
    }
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void* ld_memset(void* dst, int c, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    uint8_t byte = (uint8_t)c;
    if (n >= 16U) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = byte;
            n--;
        }
        uint64_t word = (uint64_t)byte * 0x0101010101010101ULL;
        U64Alias* w = (U64Alias*)(uintptr_t)d;
        while (n >= 32U) {
            w[0] = word;
            w[1] = word;
            w[2] = word;
            w[3] = word;
            w += 4;
            n -= 32U;
        }
        while (n >= 8U) {
            *w++ = word;
            n -= 8U;
        }
        d = (uint8_t*)w;
    }
    for (size_t i = 0; i < n; i++) d[i] = byte;
    return dst;
}

const char* ld_strchr(const char* s, int c) {
    if (!s) return NULL;
    while (*s) {
        if (*s == (char)c) return s;
        s++;
    }
    return NULL;
}

void ld_strlcpy(char* dst, const char* src, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1U < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

const char* ld_basename(const char* path) {
    if (!path) return "";
    const char* last = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/') last = p + 1;
    }
    return last;
}

void ld_set_error(LdsoState* state, const char* prefix, const char* detail) {
    if (!state) return;
    size_t pos = 0;
    size_t cap = sizeof(state->dlerror_buf);
    for (size_t i = 0; prefix && prefix[i] && pos + 1U < cap; i++) {
        state->dlerror_buf[pos++] = prefix[i];
    }
    for (size_t i = 0; detail && detail[i] && pos + 1U < cap; i++) {
        state->dlerror_buf[pos++] = detail[i];
    }
    state->dlerror_buf[pos] = '\0';
    state->dlerror_pending = 1;
}

void ld_console_write(uint32_t console, const char* msg) {
#ifdef LDSO_HOST_TEST
    (void)console;
    (void)msg;
#else
    if (!console || !msg) return;
    (void)sys_rpc(console, CONSOLE_RPC_PRINT,
                  (uint64_t)(uintptr_t)msg, ld_strlen(msg));
#endif
}

__attribute__((noreturn)) void ld_die(uint32_t console, const char* msg) {
#ifdef LDSO_HOST_TEST
    (void)console;
    (void)msg;
    __builtin_trap();
#else
    ld_console_write(console, "ld-silt.so.1: ");
    ld_console_write(console, msg);
    ld_console_write(console, "\n");
    sys_exit(127);
    for (;;) {}
#endif
}
