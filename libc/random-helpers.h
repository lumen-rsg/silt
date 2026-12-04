#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Interim splitmix64 whitener used for non-cryptographic temporary names and
// early libc entropy plumbing until M3 wires VirtIO-RNG + ChaCha20/HMAC-DRBG.
static inline uint64_t silt_splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline void silt_fill_whitened_bytes(uint8_t* out, size_t length, uint64_t seed) {
    uint64_t state = seed;
    size_t offset = 0;
    while (offset < length) {
        uint64_t word = silt_splitmix64(&state);
        size_t chunk = length - offset;
        if (chunk > sizeof(word)) chunk = sizeof(word);
        memcpy(out + offset, &word, chunk);
        offset += chunk;
    }
}

static inline char* silt_validate_mktemp_template(char* tmpl) {
    if (!tmpl) {
        errno = EINVAL;
        return NULL;
    }
    size_t len = strlen(tmpl);
    if (len < 6U || memcmp(tmpl + len - 6U, "XXXXXX", 6U) != 0) {
        errno = EINVAL;
        return NULL;
    }
    return tmpl + len - 6U;
}

static inline void silt_fill_base62_suffix(char* suffix, const uint8_t* random_bytes) {
    static const char alphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (size_t i = 0; i < 6U; i++) {
        suffix[i] = alphabet[random_bytes[i] % 62U];
    }
}
