#pragma once

#include <stdint.h>

// Verify username/password against Neva's capability-scoped authd service.
// Fails closed with errno = EACCES if the process lacks the "auth" capability.
// On success returns 0 and stores the minted credential token in *token_out
// (or closes it if token_out is NULL).
int silt_auth_verify_password(const char* username, const char* password,
                              uint32_t* token_out);
