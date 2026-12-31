#pragma once

#include <stddef.h>
#include <stdint.h>

// Verify $5$ (SHA-256 crypt) or $6$ (SHA-512 crypt) shadow hashes.
// Returns 0 if password matches stored hash, -1 otherwise.
int authd_verify_sha_crypt(const char* password, const char* hash,
                           size_t hash_len);

// HMAC-midstate cached PBKDF2-HMAC-SHA256 (32-byte derived key, RFC 2898).
// Returns 0 on success, -1 on invalid arguments.
int authd_pbkdf2_sha256(const uint8_t* password, size_t password_len,
                        const uint8_t* salt, size_t salt_len,
                        uint32_t iterations, uint8_t out[32]);
