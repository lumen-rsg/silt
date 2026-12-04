#pragma once

#include <stddef.h>
#include <stdint.h>

static inline int silt_parse_ipv4(const char* src, uint32_t* host_order_out) {
    if (!src || !host_order_out || *src == '\0') return 0;
    uint32_t octets[4];
    int part = 0;
    const char* p = src;
    while (part < 4) {
        if (*p < '0' || *p > '9') return 0;
        if (*p == '0' && p[1] >= '0' && p[1] <= '9') return 0; // reject leading zeros
        uint32_t val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10U + (uint32_t)(*p - '0');
            if (val > 255U) return 0;
            p++;
        }
        octets[part++] = val;
        if (part < 4) {
            if (*p != '.') return 0;
            p++;
        }
    }
    if (*p != '\0') return 0;
    *host_order_out = (octets[0] << 24) | (octets[1] << 16)
                    | (octets[2] << 8) | octets[3];
    return 1;
}

static inline const char* silt_format_ipv4(uint32_t host_order,
                                           char* dst, size_t size) {
    if (!dst || size == 0) return NULL;
    char tmp[16];
    size_t pos = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t byte = (host_order >> ((3 - i) * 8)) & 0xFFU;
        char rev[4];
        size_t digits = 0;
        do {
            rev[digits++] = (char)('0' + (byte % 10U));
            byte /= 10U;
        } while (byte > 0);
        while (digits > 0) tmp[pos++] = rev[--digits];
        if (i < 3) tmp[pos++] = '.';
    }
    tmp[pos] = '\0';
    if (pos + 1U > size) return NULL;
    for (size_t i = 0; i <= pos; i++) dst[i] = tmp[i];
    return dst;
}
