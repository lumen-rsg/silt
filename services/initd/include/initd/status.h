#pragma once

#include <stdint.h>

typedef enum {
    INIT_STATUS_SKIPPED = 1,
    INIT_STATUS_OK = 0,
    INIT_STATUS_INVALID_ARGUMENT = -1,
    INIT_STATUS_BOUNDS = -2,
    INIT_STATUS_CORRUPT = -3,
    INIT_STATUS_NOT_FOUND = -4,
    INIT_STATUS_ALREADY_EXISTS = -5,
    INIT_STATUS_CYCLE = -6,
    INIT_STATUS_CONFLICT = -7,
    INIT_STATUS_BAD_STATE = -8,
    INIT_STATUS_BACKEND = -9,
    INIT_STATUS_TIMED_OUT = -10,
    INIT_STATUS_STALE = -11,
    INIT_STATUS_BUSY = -12,
    INIT_STATUS_DEPENDENCY = -13,
    INIT_STATUS_RATE_LIMITED = -14,
} InitStatus;

// Portable 64-bit trailing-zero count without libgcc dependency (ARM64 + MIPS32).
static inline uint16_t initd_ctz64(uint64_t x) {
#if defined(__aarch64__) || defined(__x86_64__)
    return (uint16_t)__builtin_ctzll(x);
#else
    uint32_t lo = (uint32_t)x;
    uint16_t base = 0;
    if (lo == 0U) {
        lo = (uint32_t)(x >> 32);
        base = 32U;
    }
    uint16_t n = 0;
    if ((lo & 0x0000FFFFU) == 0U) { n = (uint16_t)(n + 16U); lo >>= 16; }
    if ((lo & 0x000000FFU) == 0U) { n = (uint16_t)(n + 8U);  lo >>= 8;  }
    if ((lo & 0x0000000FU) == 0U) { n = (uint16_t)(n + 4U);  lo >>= 4;  }
    if ((lo & 0x00000003U) == 0U) { n = (uint16_t)(n + 2U);  lo >>= 2;  }
    if ((lo & 0x00000001U) == 0U) { n = (uint16_t)(n + 1U); }
    return (uint16_t)(base + n);
#endif
}
