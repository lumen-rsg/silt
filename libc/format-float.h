#pragma once

static double pop_double(va_list* arguments, enum LengthMod length) {
    if (length != LEN_CAP_L) return va_arg(*arguments, double);
    long double ld = va_arg(*arguments, long double);
#ifdef __aarch64__
    // Pure-integer IEEE-754 binary128 -> binary64 conversion so libsilt-libc.a
    // emits zero __trunctfdf2 libgcc calls (dash/other apps omit libgcc.a).
    uint64_t words[2];
    const unsigned char* src = (const unsigned char*)&ld;
    unsigned char* dst = (unsigned char*)words;
    for (size_t i = 0; i < sizeof(words); i++) dst[i] = src[i];
    uint64_t lo = words[0];
    uint64_t hi = words[1];
    uint64_t sign = (hi >> 63) << 63;
    int32_t exp128 = (int32_t)((hi >> 48) & 0x7fffU);
    uint64_t frac_hi = hi & 0x0000ffffffffffffULL;
    uint64_t out = 0;
    if (exp128 == 0x7fff) {
        out = sign | 0x7ff0000000000000ULL | ((frac_hi | lo) ? 0x0008000000000000ULL : 0ULL);
    } else if (exp128 == 0) {
        out = sign;
    } else {
        int32_t exp64 = exp128 - 16383 + 1023;
        if (exp64 >= 2047) {
            out = sign | 0x7ff0000000000000ULL;
        } else if (exp64 <= 0) {
            int shift = 1 - exp64;
            if (shift <= 53) {
                uint64_t sig = (1ULL << 52) | (frac_hi << 4) | (lo >> 60);
                uint64_t mant = (shift == 53) ? 0ULL : (sig >> shift);
                out = sign | mant;
            } else {
                out = sign;
            }
        } else {
            uint64_t mant = (frac_hi << 4) | (lo >> 60);
            uint64_t rem = lo & 0x0fffffffffffffffULL;
            if (rem > 0x0800000000000000ULL
                || (rem == 0x0800000000000000ULL && (mant & 1ULL))) {
                mant++;
                if (mant >= (1ULL << 52)) {
                    mant = 0;
                    exp64++;
                }
            }
            out = (exp64 >= 2047) ? (sign | 0x7ff0000000000000ULL)
                                  : (sign | ((uint64_t)exp64 << 52) | mant);
        }
    }
    double d;
    unsigned char* dout = (unsigned char*)&d;
    const unsigned char* din = (const unsigned char*)&out;
    for (size_t i = 0; i < sizeof(d); i++) dout[i] = din[i];
    return d;
#else
    return (double)ld;
#endif
}

static uint64_t double_bits(double value) {
    uint64_t bits = 0;
    const unsigned char* src = (const unsigned char*)&value;
    unsigned char* dst = (unsigned char*)&bits;
    for (size_t i = 0; i < sizeof(bits); i++) dst[i] = src[i];
    return bits;
}

static void emit_padded_float(FormatBuffer* buffer, const char* prefix, size_t prefix_len,
                              const char* body, size_t body_len,
                              int left, int zero_pad, int width) {
    size_t total = prefix_len + body_len;
    size_t pad = (width > 0 && (size_t)width > total) ? (size_t)width - total : 0;
    if (!left && !zero_pad) append_repeat(buffer, ' ', pad);
    for (size_t i = 0; i < prefix_len; i++) append_character(buffer, prefix[i]);
    if (!left && zero_pad) append_repeat(buffer, '0', pad);
    for (size_t i = 0; i < body_len; i++) append_character(buffer, body[i]);
    if (left) append_repeat(buffer, ' ', pad);
}

static void append_hex_float(FormatBuffer* buffer, uint64_t bits, int uppercase,
                             const char* prefix, size_t prefix_len,
                             int left, int alt, int zero_pad, int width, int precision) {
    int exp_raw = (int)((bits >> 52) & 0x7ffU);
    uint64_t frac = bits & 0x000fffffffffffffULL;
    const char* hex = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char lead = '1';
    int exp2 = exp_raw - 1023;
    if (exp_raw == 0) {
        if (frac == 0) {
            lead = '0';
            exp2 = 0;
        } else {
            lead = '0';
            exp2 = -1022;
        }
    }

    char frac_digits[64];
    int sig_nibbles = 0;
    for (int i = 0; i < 13; i++) {
        int nib = (int)((frac >> (48 - i * 4)) & 0xfU);
        frac_digits[i] = hex[nib];
        if (nib != 0) sig_nibbles = i + 1;
    }
    int n_frac = precision >= 0 ? precision : sig_nibbles;
    if (precision >= 0 && precision < 13) {
        int round_nib = (int)((frac >> (48 - precision * 4)) & 0xfU);
        if (round_nib >= 8) {
            int carry = 1;
            for (int i = precision - 1; i >= 0 && carry; i--) {
                int v = 0;
                char c = frac_digits[i];
                if (c >= '0' && c <= '9') v = c - '0';
                else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
                else v = c - 'A' + 10;
                v += carry;
                carry = v >> 4;
                frac_digits[i] = hex[v & 0xf];
            }
            if (carry) lead = (char)(lead + 1);
        }
    }

    char body[128];
    size_t blen = 0;
    body[blen++] = '0';
    body[blen++] = uppercase ? 'X' : 'x';
    body[blen++] = lead;
    if (n_frac > 0 || alt) {
        body[blen++] = '.';
        for (int i = 0; i < n_frac && blen < sizeof(body) - 16; i++) {
            body[blen++] = (i < 13) ? frac_digits[i] : '0';
        }
    }
    body[blen++] = uppercase ? 'P' : 'p';
    body[blen++] = exp2 < 0 ? '-' : '+';
    unsigned uexp = (unsigned)(exp2 < 0 ? -exp2 : exp2);
    char edigits[64];
    size_t ecnt = format_unsigned_digits(edigits, uexp, 10, 0);
    while (ecnt > 0) body[blen++] = edigits[--ecnt];
    emit_padded_float(buffer, prefix, prefix_len, body, blen, left, zero_pad, width);
}

static void append_float(FormatBuffer* buffer, double value, char conv,
                         int left, int plus, int space, int alt,
                         int zero_pad, int width, int precision) {
    uint64_t bits = double_bits(value);
    int negative = (bits >> 63) != 0;
    int exp_raw = (int)((bits >> 52) & 0x7ffU);
    uint64_t frac = bits & 0x000fffffffffffffULL;
    int uppercase = (conv == 'F' || conv == 'E' || conv == 'G' || conv == 'A');

    const char* prefix = "";
    size_t prefix_len = 0;
    if (negative) { prefix = "-"; prefix_len = 1; }
    else if (plus) { prefix = "+"; prefix_len = 1; }
    else if (space) { prefix = " "; prefix_len = 1; }

    if (exp_raw == 0x7ff) {
        if (frac != 0) {
            const char* s = uppercase ? "NAN" : "nan";
            emit_padded_float(buffer, negative ? "-" : (plus ? "+" : (space ? " " : "")),
                              (negative || plus || space) ? 1U : 0U, s, 3U, left, 0, width);
        } else {
            const char* s = uppercase ? "INF" : "inf";
            emit_padded_float(buffer, prefix, prefix_len, s, 3U, left, 0, width);
        }
        return;
    }

    if (conv == 'a' || conv == 'A') {
        append_hex_float(buffer, bits, uppercase, prefix, prefix_len,
                         left, alt, zero_pad, width, precision);
        return;
    }

    double mag = negative ? -value : value;
    int exp10 = 0;
    char digits[40];
    int max_digits = 18;
    if (mag == 0.0) {
        for (int i = 0; i < max_digits; i++) digits[i] = '0';
    } else {
        static const double pow10_up[] = { 1e256, 1e128, 1e64, 1e32, 1e16, 1e8, 1e4, 1e2, 1e1 };
        static const double pow10_dn[] = { 1e-256, 1e-128, 1e-64, 1e-32, 1e-16, 1e-8, 1e-4, 1e-2, 1e-1 };
        static const int pow10_exp[] = { 256, 128, 64, 32, 16, 8, 4, 2, 1 };
        if (mag >= 10.0) {
            for (size_t i = 0; i < 9; i++) {
                if (mag >= pow10_up[i]) {
                    mag *= pow10_dn[i];
                    exp10 += pow10_exp[i];
                }
            }
            while (mag >= 10.0) { mag *= 0.1; exp10++; }
        } else if (mag < 1.0) {
            for (size_t i = 0; i < 9; i++) {
                if (mag < pow10_dn[i] * 10.0) {
                    mag *= pow10_up[i];
                    exp10 -= pow10_exp[i];
                }
            }
            while (mag < 1.0) { mag *= 10.0; exp10--; }
        }
        for (int i = 0; i < max_digits; i++) {
            int d = (int)mag;
            if (d < 0) d = 0;
            if (d > 9) d = 9;
            digits[i] = (char)('0' + d);
            mag = (mag - (double)d) * 10.0;
        }
    }

    char mode = (conv == 'f' || conv == 'F') ? 'f' : (conv == 'e' || conv == 'E') ? 'e' : 'g';
    int prec = precision < 0 ? 6 : precision;
    int strip_trailing = 0;
    if (mode == 'g') {
        int sig = (prec == 0) ? 1 : prec;
        int sig_round = sig < max_digits ? sig : max_digits - 1;
        if (sig_round > 0 && digits[sig_round] >= '5') {
            int carry = 1;
            for (int i = sig_round - 1; i >= 0 && carry; i--) {
                int v = (digits[i] - '0') + carry;
                digits[i] = (char)('0' + (v % 10));
                carry = v / 10;
            }
            if (carry) {
                for (int i = max_digits - 1; i > 0; i--) digits[i] = digits[i - 1];
                digits[0] = '1';
                exp10++;
            }
            for (int i = sig_round; i < max_digits; i++) digits[i] = '0';
        }
        if (exp10 < -4 || exp10 >= sig) {
            mode = 'e';
            prec = sig - 1;
        } else {
            mode = 'f';
            prec = sig - 1 - exp10;
            if (prec < 0) prec = 0;
        }
        strip_trailing = !alt;
    }

    char body[512];
    size_t blen = 0;
    if (mode == 'e') {
        int round_idx = 1 + prec;
        if (conv != 'g' && conv != 'G' && round_idx > 0 && round_idx < max_digits && digits[round_idx] >= '5') {
            int carry = 1;
            for (int i = round_idx - 1; i >= 0 && carry; i--) {
                int v = (digits[i] - '0') + carry;
                digits[i] = (char)('0' + (v % 10));
                carry = v / 10;
            }
            if (carry) {
                for (int i = max_digits - 1; i > 0; i--) digits[i] = digits[i - 1];
                digits[0] = '1';
                exp10++;
            }
        }
        body[blen++] = digits[0];
        if (prec > 0 || alt) {
            body[blen++] = '.';
            size_t dot_pos = blen;
            for (int i = 1; i <= prec && blen < sizeof(body) - 16; i++) {
                body[blen++] = (i < max_digits) ? digits[i] : '0';
            }
            if (strip_trailing) {
                while (blen > dot_pos && body[blen - 1] == '0') blen--;
                if (blen == dot_pos) blen--;
            }
        }
        body[blen++] = uppercase ? 'E' : 'e';
        body[blen++] = exp10 < 0 ? '-' : '+';
        unsigned uexp = (unsigned)(exp10 < 0 ? -exp10 : exp10);
        if (uexp < 10U) body[blen++] = '0';
        char edigits[64];
        size_t ecnt = format_unsigned_digits(edigits, uexp, 10, 0);
        while (ecnt > 0) body[blen++] = edigits[--ecnt];
    } else {
        // Fixed-point %f
        int total_sig = exp10 + 1 + prec;
        if (conv != 'g' && conv != 'G' && total_sig >= 0 && total_sig < max_digits) {
            if (digits[total_sig] >= '5') {
                int carry = 1;
                for (int i = total_sig - 1; i >= 0 && carry; i--) {
                    int v = (digits[i] - '0') + carry;
                    digits[i] = (char)('0' + (v % 10));
                    carry = v / 10;
                }
                if (carry) {
                    for (int i = max_digits - 1; i > 0; i--) digits[i] = digits[i - 1];
                    digits[0] = '1';
                    exp10++;
                }
            }
        }
        if (exp10 < 0) {
            body[blen++] = '0';
            if (prec > 0 || alt) {
                body[blen++] = '.';
                size_t dot_pos = blen;
                int lead_zeros = -exp10 - 1;
                for (int i = 0; i < prec && blen < sizeof(body) - 2; i++) {
                    if (i < lead_zeros) body[blen++] = '0';
                    else {
                        int di = i - lead_zeros;
                        body[blen++] = (di < max_digits) ? digits[di] : '0';
                    }
                }
                if (strip_trailing) {
                    while (blen > dot_pos && body[blen - 1] == '0') blen--;
                    if (blen == dot_pos) blen--;
                }
            }
        } else {
            for (int i = 0; i <= exp10 && blen < sizeof(body) - 2; i++) {
                body[blen++] = (i < max_digits) ? digits[i] : '0';
            }
            if (prec > 0 || alt) {
                body[blen++] = '.';
                size_t dot_pos = blen;
                for (int i = 0; i < prec && blen < sizeof(body) - 2; i++) {
                    int di = exp10 + 1 + i;
                    body[blen++] = (di < max_digits) ? digits[di] : '0';
                }
                if (strip_trailing) {
                    while (blen > dot_pos && body[blen - 1] == '0') blen--;
                    if (blen == dot_pos) blen--;
                }
            }
        }
    }
    emit_padded_float(buffer, prefix, prefix_len, body, blen, left, zero_pad, width);
}
