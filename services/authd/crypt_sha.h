#pragma once

#include <stddef.h>

// Verify $5$ (SHA-256 crypt) or $6$ (SHA-512 crypt) shadow hashes.
// Returns 0 if password matches stored hash, -1 otherwise.
int authd_verify_sha_crypt(const char* password, const char* hash,
                           size_t hash_len);
