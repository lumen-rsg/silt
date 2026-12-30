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

static inline int silt_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Parse an IPv6 text address (RFC 4291, including :: compression and
// embedded IPv4 dotted-quad tail such as ::ffff:192.0.2.128) into 16
// network-order bytes. Returns 1 on success, 0 on invalid syntax.
static inline int silt_parse_ipv6(const char* src, uint8_t out[16]) {
    if (!src || !out || *src == '\0') return 0;
    uint16_t groups[8];
    int n_groups = 0;
    int compress_pos = -1;
    const char* p = src;

    if (*p == ':') {
        if (p[1] != ':') return 0;
        compress_pos = 0;
        p += 2;
        if (*p == '\0') {
            for (int i = 0; i < 16; i++) out[i] = 0;
            return 1;
        }
    }

    while (*p != '\0') {
        if (n_groups >= 8) return 0;
        // Check for embedded IPv4 tail (e.g., ::ffff:127.0.0.1)
        const char* probe = p;
        int saw_dot = 0;
        while (*probe && *probe != ':') {
            if (*probe == '.') {
                saw_dot = 1;
                break;
            }
            probe++;
        }
        if (saw_dot) {
            if (n_groups > 6) return 0;
            uint32_t v4 = 0;
            if (!silt_parse_ipv4(p, &v4)) return 0;
            groups[n_groups++] = (uint16_t)(v4 >> 16);
            groups[n_groups++] = (uint16_t)(v4 & 0xFFFFU);
            break;
        }

        uint32_t val = 0;
        int digits = 0;
        while (digits < 4) {
            int nib = silt_hex_nibble(*p);
            if (nib < 0) break;
            val = (val << 4) | (uint32_t)nib;
            digits++;
            p++;
        }
        if (digits == 0) return 0;
        groups[n_groups++] = (uint16_t)val;

        if (*p == '\0') break;
        if (*p != ':') return 0;
        p++;
        if (*p == ':') {
            if (compress_pos >= 0) return 0; // multiple :: not allowed
            compress_pos = n_groups;
            p++;
            if (*p == '\0') break;
        } else if (*p == '\0') {
            return 0; // trailing single ':'
        }
    }

    uint16_t final_groups[8];
    if (compress_pos >= 0) {
        if (n_groups >= 8) return 0; // :: must compress at least one group
        int zeros = 8 - n_groups;
        int dst_i = 0;
        for (int i = 0; i < compress_pos; i++) final_groups[dst_i++] = groups[i];
        for (int i = 0; i < zeros; i++) final_groups[dst_i++] = 0;
        for (int i = compress_pos; i < n_groups; i++) final_groups[dst_i++] = groups[i];
    } else {
        if (n_groups != 8) return 0;
        for (int i = 0; i < 8; i++) final_groups[i] = groups[i];
    }

    for (int i = 0; i < 8; i++) {
        out[i * 2] = (uint8_t)(final_groups[i] >> 8);
        out[i * 2 + 1] = (uint8_t)(final_groups[i] & 0xFFU);
    }
    return 1;
}

// Format 16 network-order IPv6 bytes per RFC 5952 canonical text representation
// (including ::ffff:a.b.c.d for IPv4-mapped addresses).
static inline const char* silt_format_ipv6(const uint8_t addr[16],
                                           char* dst, size_t size) {
    if (!addr || !dst || size == 0) return NULL;
    static const char k_hex[] = "0123456789abcdef";
    uint16_t g[8];
    for (int i = 0; i < 8; i++) {
        g[i] = (uint16_t)(((uint16_t)addr[i * 2] << 8) | (uint16_t)addr[i * 2 + 1]);
    }

    // IPv4-mapped IPv6 address (::ffff:a.b.c.d)
    int is_v4mapped = (g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0
                       && g[4] == 0 && g[5] == 0xFFFFU);
    char tmp[46];
    size_t pos = 0;
    if (is_v4mapped) {
        const char* pfx = "::ffff:";
        for (size_t i = 0; pfx[i]; i++) tmp[pos++] = pfx[i];
        uint32_t v4 = ((uint32_t)addr[12] << 24) | ((uint32_t)addr[13] << 16)
                    | ((uint32_t)addr[14] << 8) | (uint32_t)addr[15];
        char v4buf[16];
        if (!silt_format_ipv4(v4, v4buf, sizeof(v4buf))) return NULL;
        for (size_t i = 0; v4buf[i]; i++) tmp[pos++] = v4buf[i];
        tmp[pos] = '\0';
    } else {
        // Find longest run of >= 2 consecutive zero groups (leftmost wins ties).
        int best_start = -1, best_len = 0;
        int cur_start = -1, cur_len = 0;
        for (int i = 0; i < 8; i++) {
            if (g[i] == 0) {
                if (cur_start < 0) { cur_start = i; cur_len = 1; }
                else cur_len++;
                if (cur_len >= 2 && cur_len > best_len) {
                    best_start = cur_start;
                    best_len = cur_len;
                }
            } else {
                cur_start = -1;
                cur_len = 0;
            }
        }
        for (int i = 0; i < 8; ) {
            if (i == best_start) {
                tmp[pos++] = ':';
                tmp[pos++] = ':';
                i += best_len;
                continue;
            }
            if (i > 0 && !(best_start >= 0 && i == best_start + best_len)) {
                tmp[pos++] = ':';
            }
            uint16_t v = g[i];
            int started = 0;
            for (int shift = 12; shift >= 0; shift -= 4) {
                uint8_t nib = (uint8_t)((v >> shift) & 0xFU);
                if (nib != 0 || started || shift == 0) {
                    tmp[pos++] = k_hex[nib];
                    started = 1;
                }
            }
            i++;
        }
        tmp[pos] = '\0';
    }
    if (pos + 1U > size) return NULL;
    for (size_t i = 0; i <= pos; i++) dst[i] = tmp[i];
    return dst;
}
