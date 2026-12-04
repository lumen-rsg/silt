#pragma once

static inline unsigned int stdc_leading_zeros_ull(unsigned long long value) {
    return value ? (unsigned int)__builtin_clzll(value)
                 : (unsigned int)(sizeof(value) * 8U);
}
