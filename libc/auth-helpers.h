#pragma once

#include <stddef.h>
#include <stdint.h>

static inline void silt_auth_secure_wipe(volatile void* ptr, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0;
}

static inline int silt_auth_build_request(const char* username,
                                          const char* password,
                                          char* buf, size_t cap,
                                          size_t* len_out) {
    if (!username || !password || !buf || !len_out) return -1;
    size_t ulen = 0;
    while (username[ulen] != '\0') {
        if (++ulen >= 32U) return -1;
    }
    size_t plen = 0;
    while (password[plen] != '\0') {
        if (++plen >= 128U) return -1;
    }
    if (ulen == 0 || ulen + 1U + plen + 1U > cap) return -1;
    for (size_t i = 0; i < ulen; i++) buf[i] = username[i];
    buf[ulen] = '\0';
    for (size_t i = 0; i < plen; i++) buf[ulen + 1U + i] = password[i];
    buf[ulen + 1U + plen] = '\0';
    *len_out = ulen + 1U + plen + 1U;
    return 0;
}
