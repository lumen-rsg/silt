#include <stdint.h>
#include <string.h>

// Minimal IEEE-754 soft-float libcalls for MIPS32 (-msoft-float) without libgcc.
// Uses integer bit manipulation and memcpy to avoid recursive float libcalls.

static uint64_t df_to_bits(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static double bits_to_df(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static uint32_t sf_to_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static float bits_to_sf(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void df_unpack(uint64_t bits, int* sign, int* exp, uint64_t* frac) {
    *sign = (int)(bits >> 63);
    *exp = (int)((bits >> 52) & 0x7ffU);
    *frac = bits & ((1ULL << 52) - 1ULL);
    if (*exp > 0 && *exp < 0x7ff) {
        *frac |= (1ULL << 52);
    } else if (*exp == 0 && *frac != 0) {
        *exp = 1;
        while ((*frac & (1ULL << 52)) == 0) {
            *frac <<= 1;
            (*exp)--;
        }
    }
}

static uint64_t df_pack(int sign, int exp, uint64_t frac) {
    if (frac == 0) {
        return ((uint64_t)sign << 63);
    }
    while (frac >= (1ULL << 53)) {
        frac >>= 1;
        exp++;
    }
    while (frac < (1ULL << 52) && exp > 0) {
        frac <<= 1;
        exp--;
    }
    if (exp >= 0x7ff) {
        return ((uint64_t)sign << 63) | (0x7ffULL << 52);
    }
    if (exp <= 0) {
        int shift = 1 - exp;
        if (shift >= 53) {
            return ((uint64_t)sign << 63);
        }
        frac >>= shift;
        return ((uint64_t)sign << 63) | (frac & ((1ULL << 52) - 1ULL));
    }
    return ((uint64_t)sign << 63) | ((uint64_t)exp << 52) | (frac & ((1ULL << 52) - 1ULL));
}

static int df_is_nan(uint64_t bits) {
    return ((bits >> 52) & 0x7ffU) == 0x7ffU && (bits & ((1ULL << 52) - 1ULL)) != 0;
}

double __adddf3(double a, double b) {
    uint64_t ua = df_to_bits(a);
    uint64_t ub = df_to_bits(b);
    if (df_is_nan(ua)) return a;
    if (df_is_nan(ub)) return b;

    int sa, ea, sb, eb;
    uint64_t fa, fb;
    df_unpack(ua, &sa, &ea, &fa);
    df_unpack(ub, &sb, &eb, &fb);

    if (ea == 0x7ff) {
        if (eb == 0x7ff && sa != sb) return bits_to_df(0x7ff8000000000000ULL);
        return a;
    }
    if (eb == 0x7ff) return b;
    if (fa == 0) return b;
    if (fb == 0) return a;

    if (ea < eb || (ea == eb && fa < fb)) {
        int ts = sa; sa = sb; sb = ts;
        int te = ea; ea = eb; eb = te;
        uint64_t tf = fa; fa = fb; fb = tf;
    }

    int diff = ea - eb;
    fa <<= 3;
    fb = (diff >= 56) ? 0ULL : ((fb << 3) >> diff);

    if (sa == sb) {
        fa += fb;
    } else {
        fa -= fb;
        if (fa == 0) return bits_to_df(0ULL);
    }

    while (fa >= (1ULL << 56)) {
        fa >>= 1;
        ea++;
    }
    while (fa < (1ULL << 55)) {
        fa <<= 1;
        ea--;
    }
    uint64_t round = fa & 7ULL;
    fa >>= 3;
    if (round > 4ULL || (round == 4ULL && (fa & 1ULL))) {
        fa++;
    }
    return bits_to_df(df_pack(sa, ea, fa));
}

double __subdf3(double a, double b) {
    return __adddf3(a, bits_to_df(df_to_bits(b) ^ (1ULL << 63)));
}

double __muldf3(double a, double b) {
    uint64_t ua = df_to_bits(a);
    uint64_t ub = df_to_bits(b);
    if (df_is_nan(ua)) return a;
    if (df_is_nan(ub)) return b;

    int sa, ea, sb, eb;
    uint64_t fa, fb;
    df_unpack(ua, &sa, &ea, &fa);
    df_unpack(ub, &sb, &eb, &fb);
    int sr = sa ^ sb;

    if (ea == 0x7ff || eb == 0x7ff) {
        if (fa == 0 || fb == 0) return bits_to_df(0x7ff8000000000000ULL);
        return bits_to_df(((uint64_t)sr << 63) | (0x7ffULL << 52));
    }
    if (fa == 0 || fb == 0) {
        return bits_to_df((uint64_t)sr << 63);
    }

    // 53x53 -> high 54 bits via 32-bit splits
    uint64_t a_hi = fa >> 26;
    uint64_t a_lo = fa & ((1ULL << 26) - 1ULL);
    uint64_t b_hi = fb >> 26;
    uint64_t b_lo = fb & ((1ULL << 26) - 1ULL);

    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_hi * b_lo + a_lo * b_hi + (p0 >> 26);
    uint64_t hi = a_hi * b_hi + (p1 >> 26);
    // fa, fb in [2^52, 2^53), so hi in [2^52, 2^54)
    int er = ea + eb - 1023;
    return bits_to_df(df_pack(sr, er, hi));
}

double __divdf3(double a, double b) {
    uint64_t ua = df_to_bits(a);
    uint64_t ub = df_to_bits(b);
    if (df_is_nan(ua)) return a;
    if (df_is_nan(ub)) return b;

    int sa, ea, sb, eb;
    uint64_t fa, fb;
    df_unpack(ua, &sa, &ea, &fa);
    df_unpack(ub, &sb, &eb, &fb);
    int sr = sa ^ sb;

    if (ea == 0x7ff) {
        if (eb == 0x7ff) return bits_to_df(0x7ff8000000000000ULL);
        return bits_to_df(((uint64_t)sr << 63) | (0x7ffULL << 52));
    }
    if (eb == 0x7ff) return bits_to_df((uint64_t)sr << 63);
    if (fb == 0) {
        if (fa == 0) return bits_to_df(0x7ff8000000000000ULL);
        return bits_to_df(((uint64_t)sr << 63) | (0x7ffULL << 52));
    }
    if (fa == 0) return bits_to_df((uint64_t)sr << 63);

    int er = ea - eb + 1023;
    uint64_t rem = fa;
    uint64_t quo = 0;
    for (int i = 52; i >= 0; i--) {
        if (rem >= fb) {
            rem -= fb;
            quo |= (1ULL << i);
        }
        rem <<= 1;
    }
    if (rem >= fb) {
        quo++;
    }
    return bits_to_df(df_pack(sr, er, quo));
}

double __floatsidf(int32_t i) {
    if (i == 0) return bits_to_df(0ULL);
    int sign = i < 0 ? 1 : 0;
    uint64_t mag = sign ? (uint64_t)(-(int64_t)i) : (uint64_t)i;
    int exp = 1023 + 52;
    return bits_to_df(df_pack(sign, exp, mag));
}

double __floatunsidf(uint32_t u) {
    if (u == 0) return bits_to_df(0ULL);
    return bits_to_df(df_pack(0, 1023 + 52, (uint64_t)u));
}

int32_t __fixdfsi(double a) {
    uint64_t ua = df_to_bits(a);
    if (df_is_nan(ua)) return 0;
    int sign, exp;
    uint64_t frac;
    df_unpack(ua, &sign, &exp, &frac);
    int shift = exp - 1023;
    if (shift < 0) return 0;
    if (shift >= 31) return sign ? INT32_MIN : INT32_MAX;
    uint64_t val = frac >> (52 - shift);
    return sign ? -(int32_t)val : (int32_t)val;
}

uint32_t __fixunsdfsi(double a) {
    uint64_t ua = df_to_bits(a);
    if (df_is_nan(ua) || (ua >> 63) != 0) return 0;
    int sign, exp;
    uint64_t frac;
    df_unpack(ua, &sign, &exp, &frac);
    int shift = exp - 1023;
    if (shift < 0) return 0;
    if (shift >= 32) return UINT32_MAX;
    return (uint32_t)(frac >> (52 - shift));
}

int __unorddf2(double a, double b) {
    return df_is_nan(df_to_bits(a)) || df_is_nan(df_to_bits(b));
}

static int df_cmp(double a, double b, int nan_ret) {
    uint64_t ua = df_to_bits(a);
    uint64_t ub = df_to_bits(b);
    if (df_is_nan(ua) || df_is_nan(ub)) return nan_ret;
    if (((ua | ub) & ~(1ULL << 63)) == 0) return 0;
    int sa = (int)(ua >> 63);
    int sb = (int)(ub >> 63);
    if (sa != sb) return sa ? -1 : 1;
    if (ua == ub) return 0;
    return sa ? ((ua > ub) ? -1 : 1) : ((ua < ub) ? -1 : 1);
}

int __eqdf2(double a, double b) { return df_cmp(a, b, 1); }
int __nedf2(double a, double b) { return df_cmp(a, b, 1); }
int __ltdf2(double a, double b) { return df_cmp(a, b, 1); }
int __ledf2(double a, double b) { return df_cmp(a, b, 1); }
int __gtdf2(double a, double b) { return df_cmp(a, b, -1); }
int __gedf2(double a, double b) { return df_cmp(a, b, -1); }

double __extendsfdf2(float f) {
    uint32_t u = sf_to_bits(f);
    int sign = (int)(u >> 31);
    int exp = (int)((u >> 23) & 0xffU);
    uint64_t frac = u & ((1U << 23) - 1U);
    if (exp == 0xff) {
        return bits_to_df(((uint64_t)sign << 63) | (0x7ffULL << 52) | (frac << 29));
    }
    if (exp == 0 && frac == 0) {
        return bits_to_df((uint64_t)sign << 63);
    }
    if (exp == 0) {
        exp = 1;
        while ((frac & (1U << 23)) == 0) {
            frac <<= 1;
            exp--;
        }
    } else {
        frac |= (1U << 23);
    }
    return bits_to_df(df_pack(sign, exp - 127 + 1023, frac << 29));
}

float __truncdfsf2(double d) {
    uint64_t u = df_to_bits(d);
    uint32_t sign = (uint32_t)(u >> 63) << 31;
    if (df_is_nan(u)) return bits_to_sf(sign | 0x7fc00000U);
    int sign_i, exp;
    uint64_t frac;
    df_unpack(u, &sign_i, &exp, &frac);
    if (exp == 0x7ff) return bits_to_sf(sign | 0x7f800000U);
    if (frac == 0) return bits_to_sf(sign);
    int fexp = exp - 1023 + 127;
    if (fexp >= 0xff) return bits_to_sf(sign | 0x7f800000U);
    uint32_t ffrac = (uint32_t)(frac >> 29);
    if (fexp <= 0) {
        int shift = 1 - fexp;
        if (shift >= 24) return bits_to_sf(sign);
        return bits_to_sf(sign | (ffrac >> shift));
    }
    return bits_to_sf(sign | ((uint32_t)fexp << 23) | (ffrac & 0x7fffffU));
}

double __floatdidf(int64_t i) {
    if (i == 0) return bits_to_df(0ULL);
    int sign = i < 0 ? 1 : 0;
    uint64_t mag = sign ? (uint64_t)(-(i + 1)) + 1ULL : (uint64_t)i;
    int exp = 1023 + 52;
    while (mag >= (1ULL << 56)) {
        mag >>= 1;
        exp++;
    }
    return bits_to_df(df_pack(sign, exp, mag));
}

double __floatundidf(uint64_t u) {
    if (u == 0) return bits_to_df(0ULL);
    int exp = 1023 + 52;
    while (u >= (1ULL << 56)) {
        u >>= 1;
        exp++;
    }
    return bits_to_df(df_pack(0, exp, u));
}

int64_t __fixdfdi(double a) {
    uint64_t ua = df_to_bits(a);
    if (df_is_nan(ua)) return 0;
    int sign, exp;
    uint64_t frac;
    df_unpack(ua, &sign, &exp, &frac);
    int shift = exp - 1023;
    if (shift < 0) return 0;
    if (shift >= 63) return sign ? INT64_MIN : INT64_MAX;
    uint64_t val = (shift >= 52) ? (frac << (shift - 52)) : (frac >> (52 - shift));
    return sign ? -(int64_t)val : (int64_t)val;
}

uint64_t __fixunsdfdi(double a) {
    uint64_t ua = df_to_bits(a);
    if (df_is_nan(ua) || (ua >> 63) != 0) return 0;
    int sign, exp;
    uint64_t frac;
    df_unpack(ua, &sign, &exp, &frac);
    int shift = exp - 1023;
    if (shift < 0) return 0;
    if (shift >= 64) return UINT64_MAX;
    return (shift >= 52) ? (frac << (shift - 52)) : (frac >> (52 - shift));
}

float __addsf3(float a, float b) { return __truncdfsf2(__adddf3(__extendsfdf2(a), __extendsfdf2(b))); }
float __subsf3(float a, float b) { return __truncdfsf2(__subdf3(__extendsfdf2(a), __extendsfdf2(b))); }
float __mulsf3(float a, float b) { return __truncdfsf2(__muldf3(__extendsfdf2(a), __extendsfdf2(b))); }
float __divsf3(float a, float b) { return __truncdfsf2(__divdf3(__extendsfdf2(a), __extendsfdf2(b))); }
float __floatsisf(int32_t i) { return __truncdfsf2(__floatsidf(i)); }
float __floatunsisf(uint32_t u) { return __truncdfsf2(__floatunsidf(u)); }
int32_t __fixsfsi(float a) { return __fixdfsi(__extendsfdf2(a)); }
uint32_t __fixunssfsi(float a) { return __fixunsdfsi(__extendsfdf2(a)); }
int __unordsf2(float a, float b) { return __unorddf2(__extendsfdf2(a), __extendsfdf2(b)); }
int __eqsf2(float a, float b) { return __eqdf2(__extendsfdf2(a), __extendsfdf2(b)); }
int __nesf2(float a, float b) { return __nedf2(__extendsfdf2(a), __extendsfdf2(b)); }
int __ltsf2(float a, float b) { return __ltdf2(__extendsfdf2(a), __extendsfdf2(b)); }
int __lesf2(float a, float b) { return __ledf2(__extendsfdf2(a), __extendsfdf2(b)); }
int __gtsf2(float a, float b) { return __gtdf2(__extendsfdf2(a), __extendsfdf2(b)); }
int __gesf2(float a, float b) { return __gedf2(__extendsfdf2(a), __extendsfdf2(b)); }

static uint64_t udivmod64(uint64_t n, uint64_t d, uint64_t* rem_out) {
    if (d == 0) {
        if (rem_out) *rem_out = 0;
        return 0;
    }
    uint64_t q = 0;
    uint64_t r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1ULL);
        if (r >= d) {
            r -= d;
            q |= (1ULL << i);
        }
    }
    if (rem_out) *rem_out = r;
    return q;
}

uint64_t __udivdi3(uint64_t n, uint64_t d) {
    return udivmod64(n, d, NULL);
}

uint64_t __umoddi3(uint64_t n, uint64_t d) {
    uint64_t r = 0;
    (void)udivmod64(n, d, &r);
    return r;
}

int64_t __divdi3(int64_t n, int64_t d) {
    int neg = (n < 0) ^ (d < 0);
    uint64_t un = n < 0 ? (uint64_t)(-(n + 1)) + 1ULL : (uint64_t)n;
    uint64_t ud = d < 0 ? (uint64_t)(-(d + 1)) + 1ULL : (uint64_t)d;
    uint64_t q = udivmod64(un, ud, NULL);
    return neg ? -(int64_t)q : (int64_t)q;
}

int64_t __moddi3(int64_t n, int64_t d) {
    int neg = n < 0;
    uint64_t un = n < 0 ? (uint64_t)(-(n + 1)) + 1ULL : (uint64_t)n;
    uint64_t ud = d < 0 ? (uint64_t)(-(d + 1)) + 1ULL : (uint64_t)d;
    uint64_t r = 0;
    (void)udivmod64(un, ud, &r);
    return neg ? -(int64_t)r : (int64_t)r;
}
