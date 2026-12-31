#include "crypt_sha.h"
#include "libneva.h"

#include <stdint.h>

#define CRYPT_KEY_MAX 256U
#define CRYPT_SALT_MAX 16U
#define CRYPT_ROUNDS_DEFAULT 5000U
#define CRYPT_ROUNDS_MIN 1000U
#define CRYPT_ROUNDS_MAX 250000U

static const char g_b64[] =
    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static char* crypt_to64(char* s, uint32_t u, int n) {
    while (--n >= 0) {
        *s++ = g_b64[u % 64U];
        u /= 64U;
    }
    return s;
}

static size_t append_str(char* dst, size_t cap, size_t pos, const char* src,
                         size_t len) {
    for (size_t i = 0; i < len && pos + 1U < cap; i++) {
        dst[pos++] = src[i];
    }
    if (pos < cap) dst[pos] = '\0';
    return pos;
}

static size_t append_uint(char* dst, size_t cap, size_t pos, uint32_t v) {
    char tmp[16];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v != 0 && n < (int)sizeof(tmp));
    while (n > 0 && pos + 1U < cap) {
        dst[pos++] = tmp[--n];
    }
    if (pos < cap) dst[pos] = '\0';
    return pos;
}

static int parse_rounds_and_salt(const char* setting, const char* prefix,
                                 uint32_t* rounds_out, int* explicit_rounds_out,
                                 const char** salt_out, uint32_t* slen_out) {
    for (int i = 0; i < 3; i++) {
        if (setting[i] != prefix[i]) return -1;
    }
    const char* p = setting + 3;
    uint32_t rounds = CRYPT_ROUNDS_DEFAULT;
    int explicit_rounds = 0;
    static const char rtag[] = "rounds=";
    int has_tag = 1;
    for (size_t i = 0; i < sizeof(rtag) - 1U; i++) {
        if (p[i] != rtag[i]) {
            has_tag = 0;
            break;
        }
    }
    if (has_tag) {
        p += sizeof(rtag) - 1U;
        if (*p < '0' || *p > '9') return -1;
        uint64_t val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10ULL + (uint64_t)(*p - '0');
            if (val > (uint64_t)CRYPT_ROUNDS_MAX) return -1;
            p++;
        }
        if (*p != '$') return -1;
        p++;
        rounds = val < CRYPT_ROUNDS_MIN ? CRYPT_ROUNDS_MIN : (uint32_t)val;
        explicit_rounds = 1;
    }

    uint32_t slen = 0;
    while (slen < CRYPT_SALT_MAX && p[slen] && p[slen] != '$') {
        if (p[slen] == '\n' || p[slen] == ':') return -1;
        slen++;
    }
    *rounds_out = rounds;
    *explicit_rounds_out = explicit_rounds;
    *salt_out = p;
    *slen_out = slen;
    return 0;
}

// ============================================================================
// SHA-256 ($5$)
// ============================================================================

struct CryptSha256 {
    uint64_t len;
    uint32_t h[8];
    uint8_t buf[64];
};

static inline uint32_t ror32(uint32_t n, int k) {
    return (n >> k) | (n << (32 - k));
}

#define CH32(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define MAJ32(x, y, z) (((x) & (y)) | ((z) & ((x) | (y))))
#define S0_256(x) (ror32(x, 2) ^ ror32(x, 13) ^ ror32(x, 22))
#define S1_256(x) (ror32(x, 6) ^ ror32(x, 11) ^ ror32(x, 25))
#define R0_256(x) (ror32(x, 7) ^ ror32(x, 18) ^ ((x) >> 3))
#define R1_256(x) (ror32(x, 17) ^ ror32(x, 19) ^ ((x) >> 10))

static const uint32_t K256[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

static inline uint32_t load_be32(const uint8_t* p) {
    uint32_t w;
    memcpy(&w, p, sizeof(w));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return __builtin_bswap32(w);
#else
    return w;
#endif
}

static inline uint64_t load_be64(const uint8_t* p) {
    uint64_t w;
    memcpy(&w, p, sizeof(w));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return __builtin_bswap64(w);
#else
    return w;
#endif
}

static inline void store_be32(uint8_t* p, uint32_t w) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    w = __builtin_bswap32(w);
#endif
    memcpy(p, &w, sizeof(w));
}

static inline void store_be64(uint8_t* p, uint64_t w) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    w = __builtin_bswap64(w);
#endif
    memcpy(p, &w, sizeof(w));
}

static void sha256_compress_words(uint32_t h_state[8], uint32_t W[64]) {
    for (int i = 16; i < 64; i++) {
        W[i] = R1_256(W[i - 2]) + W[i - 7] + R0_256(W[i - 15]) + W[i - 16];
    }
    uint32_t a = h_state[0], b = h_state[1], c = h_state[2], d = h_state[3];
    uint32_t e = h_state[4], f = h_state[5], g = h_state[6], h = h_state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + S1_256(e) + CH32(e, f, g) + K256[i] + W[i];
        uint32_t t2 = S0_256(a) + MAJ32(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h_state[0] += a;
    h_state[1] += b;
    h_state[2] += c;
    h_state[3] += d;
    h_state[4] += e;
    h_state[5] += f;
    h_state[6] += g;
    h_state[7] += h;
}

static void sha256_block(struct CryptSha256* s, const uint8_t* buf) {
    uint32_t W[64];
    for (int i = 0; i < 16; i++) {
        W[i] = load_be32(buf + (size_t)i * 4U);
    }
    sha256_compress_words(s->h, W);
}

// Fast fixed 96-byte (64-byte pad + 32-byte digest) SHA-256 completion in
// 32-bit word domain for PBKDF2-HMAC-SHA256 inner loop (PERF-SILT-21).
static void sha256_compress_fixed96(const uint32_t init_h[8],
                                    const uint32_t msg8[8],
                                    uint32_t out_h[8]) {
    uint32_t W[64];
    for (int i = 0; i < 8; i++) W[i] = msg8[i];
    W[8] = 0x80000000U;
    W[9] = 0U;
    W[10] = 0U;
    W[11] = 0U;
    W[12] = 0U;
    W[13] = 0U;
    W[14] = 0U;
    W[15] = 768U; // (64 + 32) * 8 bits
    for (int i = 0; i < 8; i++) out_h[i] = init_h[i];
    sha256_compress_words(out_h, W);
}

static void crypt_sha256_init(struct CryptSha256* s) {
    s->len = 0;
    s->h[0] = 0x6a09e667U;
    s->h[1] = 0xbb67ae85U;
    s->h[2] = 0x3c6ef372U;
    s->h[3] = 0xa54ff53aU;
    s->h[4] = 0x510e527fU;
    s->h[5] = 0x9b05688cU;
    s->h[6] = 0x1f83d9abU;
    s->h[7] = 0x5be0cd19U;
}

static void crypt_sha256_update(struct CryptSha256* s, const void* m, size_t len) {
    const uint8_t* p = (const uint8_t*)m;
    unsigned r = (unsigned)(s->len % 64U);
    s->len += len;
    if (r) {
        if (len < 64U - r) {
            memcpy(s->buf + r, p, len);
            return;
        }
        memcpy(s->buf + r, p, 64U - r);
        len -= 64U - r;
        p += 64U - r;
        sha256_block(s, s->buf);
    }
    for (; len >= 64U; len -= 64U, p += 64U) sha256_block(s, p);
    if (len) memcpy(s->buf, p, len);
}

static void crypt_sha256_sum(struct CryptSha256* s, uint8_t* md) {
    unsigned r = (unsigned)(s->len % 64U);
    s->buf[r++] = 0x80U;
    if (r > 56U) {
        memset(s->buf + r, 0, 64U - r);
        r = 0;
        sha256_block(s, s->buf);
    }
    memset(s->buf + r, 0, 56U - r);
    store_be64(s->buf + 56, s->len * 8ULL);
    sha256_block(s, s->buf);
    for (int i = 0; i < 8; i++) {
        store_be32(md + (size_t)i * 4U, s->h[i]);
    }
}

static void sha256_hashmd(struct CryptSha256* s, uint32_t n, const uint8_t* md) {
    uint32_t i = n;
    for (; i > 32U; i -= 32U) crypt_sha256_update(s, md, 32U);
    crypt_sha256_update(s, md, i);
}

static int sha256_crypt_hash(const char* key, const char* setting, char* out,
                             size_t out_cap) {
    size_t klen = strlen(key);
    if (klen > CRYPT_KEY_MAX) return -1;
    uint32_t r = 0, slen = 0;
    int explicit_rounds = 0;
    const char* salt = NULL;
    if (parse_rounds_and_salt(setting, "$5$", &r, &explicit_rounds, &salt,
                              &slen) < 0) {
        return -1;
    }

    struct CryptSha256 ctx;
    uint8_t md[32], kmd[32], smd[32];

    crypt_sha256_init(&ctx);
    crypt_sha256_update(&ctx, key, klen);
    crypt_sha256_update(&ctx, salt, slen);
    crypt_sha256_update(&ctx, key, klen);
    crypt_sha256_sum(&ctx, md);

    crypt_sha256_init(&ctx);
    crypt_sha256_update(&ctx, key, klen);
    crypt_sha256_update(&ctx, salt, slen);
    sha256_hashmd(&ctx, (uint32_t)klen, md);
    for (size_t i = klen; i > 0; i >>= 1) {
        if (i & 1U) crypt_sha256_update(&ctx, md, sizeof(md));
        else crypt_sha256_update(&ctx, key, klen);
    }
    crypt_sha256_sum(&ctx, md);

    crypt_sha256_init(&ctx);
    for (size_t i = 0; i < klen; i++) crypt_sha256_update(&ctx, key, klen);
    crypt_sha256_sum(&ctx, kmd);

    crypt_sha256_init(&ctx);
    for (uint32_t i = 0; i < 16U + md[0]; i++) crypt_sha256_update(&ctx, salt, slen);
    crypt_sha256_sum(&ctx, smd);

    uint32_t mod3 = 0, mod7 = 0;
    for (uint32_t i = 0; i < r; i++) {
        crypt_sha256_init(&ctx);
        if (i & 1U) sha256_hashmd(&ctx, (uint32_t)klen, kmd);
        else crypt_sha256_update(&ctx, md, sizeof(md));
        if (mod3 != 0U) crypt_sha256_update(&ctx, smd, slen);
        if (mod7 != 0U) sha256_hashmd(&ctx, (uint32_t)klen, kmd);
        if (i & 1U) crypt_sha256_update(&ctx, md, sizeof(md));
        else sha256_hashmd(&ctx, (uint32_t)klen, kmd);
        crypt_sha256_sum(&ctx, md);
        if (++mod3 == 3U) mod3 = 0U;
        if (++mod7 == 7U) mod7 = 0U;
    }

    size_t pos = append_str(out, out_cap, 0, "$5$", 3U);
    if (explicit_rounds) {
        pos = append_str(out, out_cap, pos, "rounds=", 7U);
        pos = append_uint(out, out_cap, pos, r);
        pos = append_str(out, out_cap, pos, "$", 1U);
    }
    pos = append_str(out, out_cap, pos, salt, slen);
    pos = append_str(out, out_cap, pos, "$", 1U);
    if (pos + 44U >= out_cap) {
        neva_secure_clear(&ctx, sizeof(ctx));
        neva_secure_clear(md, sizeof(md));
        neva_secure_clear(kmd, sizeof(kmd));
        neva_secure_clear(smd, sizeof(smd));
        return -1;
    }

    static const uint8_t perm[10][3] = {
        { 0, 10, 20 }, { 21, 1, 11 }, { 12, 22, 2 }, { 3, 13, 23 },
        { 24, 4, 14 }, { 15, 25, 5 }, { 6, 16, 26 }, { 27, 7, 17 },
        { 18, 28, 8 }, { 9, 19, 29 },
    };
    char* p = out + pos;
    for (int i = 0; i < 10; i++) {
        p = crypt_to64(p,
                       ((uint32_t)md[perm[i][0]] << 16)
                           | ((uint32_t)md[perm[i][1]] << 8)
                           | (uint32_t)md[perm[i][2]],
                       4);
    }
    p = crypt_to64(p, ((uint32_t)md[31] << 8) | (uint32_t)md[30], 3);
    *p = '\0';

    neva_secure_clear(&ctx, sizeof(ctx));
    neva_secure_clear(md, sizeof(md));
    neva_secure_clear(kmd, sizeof(kmd));
    neva_secure_clear(smd, sizeof(smd));
    return 0;
}

// ============================================================================
// SHA-512 ($6$)
// ============================================================================

struct CryptSha512 {
    uint64_t len;
    uint64_t h[8];
    uint8_t buf[128];
};

static inline uint64_t ror64(uint64_t n, int k) {
    return (n >> k) | (n << (64 - k));
}

#define CH64(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define MAJ64(x, y, z) (((x) & (y)) | ((z) & ((x) | (y))))
#define S0_512(x) (ror64(x, 28) ^ ror64(x, 34) ^ ror64(x, 39))
#define S1_512(x) (ror64(x, 14) ^ ror64(x, 18) ^ ror64(x, 41))
#define R0_512(x) (ror64(x, 1) ^ ror64(x, 8) ^ ((x) >> 7))
#define R1_512(x) (ror64(x, 19) ^ ror64(x, 61) ^ ((x) >> 6))

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL,
    0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL,
    0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL, 0x2de92c6f592b0275ULL,
    0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL,
    0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL,
    0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL,
    0x92722c851482353bULL, 0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL,
    0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL,
    0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL,
    0xc67178f2e372532bULL, 0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL,
    0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static void sha512_block(struct CryptSha512* s, const uint8_t* buf) {
    uint64_t W[80];
    for (int i = 0; i < 16; i++) {
        W[i] = load_be64(buf + (size_t)i * 8U);
    }
    for (int i = 16; i < 80; i++) {
        W[i] = R1_512(W[i - 2]) + W[i - 7] + R0_512(W[i - 15]) + W[i - 16];
    }
    uint64_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint64_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t t1 = h + S1_512(e) + CH64(e, f, g) + K512[i] + W[i];
        uint64_t t2 = S0_512(a) + MAJ64(a, b, c);
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha512_init(struct CryptSha512* s) {
    s->len = 0;
    s->h[0] = 0x6a09e667f3bcc908ULL;
    s->h[1] = 0xbb67ae8584caa73bULL;
    s->h[2] = 0x3c6ef372fe94f82bULL;
    s->h[3] = 0xa54ff53a5f1d36f1ULL;
    s->h[4] = 0x510e527fade682d1ULL;
    s->h[5] = 0x9b05688c2b3e6c1fULL;
    s->h[6] = 0x1f83d9abfb41bd6bULL;
    s->h[7] = 0x5be0cd19137e2179ULL;
}

static void sha512_update(struct CryptSha512* s, const void* m, size_t len) {
    const uint8_t* p = (const uint8_t*)m;
    unsigned r = (unsigned)(s->len % 128U);
    s->len += len;
    if (r) {
        if (len < 128U - r) {
            memcpy(s->buf + r, p, len);
            return;
        }
        memcpy(s->buf + r, p, 128U - r);
        len -= 128U - r;
        p += 128U - r;
        sha512_block(s, s->buf);
    }
    for (; len >= 128U; len -= 128U, p += 128U) sha512_block(s, p);
    if (len) memcpy(s->buf, p, len);
}

static void sha512_sum(struct CryptSha512* s, uint8_t* md) {
    unsigned r = (unsigned)(s->len % 128U);
    s->buf[r++] = 0x80U;
    if (r > 112U) {
        memset(s->buf + r, 0, 128U - r);
        r = 0;
        sha512_block(s, s->buf);
    }
    memset(s->buf + r, 0, 120U - r);
    store_be64(s->buf + 120, s->len * 8ULL);
    sha512_block(s, s->buf);
    for (int i = 0; i < 8; i++) {
        store_be64(md + (size_t)i * 8U, s->h[i]);
    }
}

static void sha512_hashmd(struct CryptSha512* s, uint32_t n, const uint8_t* md) {
    uint32_t i = n;
    for (; i > 64U; i -= 64U) sha512_update(s, md, 64U);
    sha512_update(s, md, i);
}

static int sha512_crypt_hash(const char* key, const char* setting, char* out,
                             size_t out_cap) {
    size_t klen = strlen(key);
    if (klen > CRYPT_KEY_MAX) return -1;
    uint32_t r = 0, slen = 0;
    int explicit_rounds = 0;
    const char* salt = NULL;
    if (parse_rounds_and_salt(setting, "$6$", &r, &explicit_rounds, &salt,
                              &slen) < 0) {
        return -1;
    }

    struct CryptSha512 ctx;
    uint8_t md[64], kmd[64], smd[64];

    sha512_init(&ctx);
    sha512_update(&ctx, key, klen);
    sha512_update(&ctx, salt, slen);
    sha512_update(&ctx, key, klen);
    sha512_sum(&ctx, md);

    sha512_init(&ctx);
    sha512_update(&ctx, key, klen);
    sha512_update(&ctx, salt, slen);
    sha512_hashmd(&ctx, (uint32_t)klen, md);
    for (size_t i = klen; i > 0; i >>= 1) {
        if (i & 1U) sha512_update(&ctx, md, sizeof(md));
        else sha512_update(&ctx, key, klen);
    }
    sha512_sum(&ctx, md);

    sha512_init(&ctx);
    for (size_t i = 0; i < klen; i++) sha512_update(&ctx, key, klen);
    sha512_sum(&ctx, kmd);

    sha512_init(&ctx);
    for (uint32_t i = 0; i < 16U + md[0]; i++) sha512_update(&ctx, salt, slen);
    sha512_sum(&ctx, smd);

    uint32_t mod3 = 0, mod7 = 0;
    for (uint32_t i = 0; i < r; i++) {
        sha512_init(&ctx);
        if (i & 1U) sha512_hashmd(&ctx, (uint32_t)klen, kmd);
        else sha512_update(&ctx, md, sizeof(md));
        if (mod3 != 0U) sha512_update(&ctx, smd, slen);
        if (mod7 != 0U) sha512_hashmd(&ctx, (uint32_t)klen, kmd);
        if (i & 1U) sha512_update(&ctx, md, sizeof(md));
        else sha512_hashmd(&ctx, (uint32_t)klen, kmd);
        sha512_sum(&ctx, md);
        if (++mod3 == 3U) mod3 = 0U;
        if (++mod7 == 7U) mod7 = 0U;
    }

    size_t pos = append_str(out, out_cap, 0, "$6$", 3U);
    if (explicit_rounds) {
        pos = append_str(out, out_cap, pos, "rounds=", 7U);
        pos = append_uint(out, out_cap, pos, r);
        pos = append_str(out, out_cap, pos, "$", 1U);
    }
    pos = append_str(out, out_cap, pos, salt, slen);
    pos = append_str(out, out_cap, pos, "$", 1U);
    if (pos + 87U >= out_cap) {
        neva_secure_clear(&ctx, sizeof(ctx));
        neva_secure_clear(md, sizeof(md));
        neva_secure_clear(kmd, sizeof(kmd));
        neva_secure_clear(smd, sizeof(smd));
        return -1;
    }

    static const uint8_t perm[21][3] = {
        { 0, 21, 42 }, { 22, 43, 1 }, { 44, 2, 23 }, { 3, 24, 45 },
        { 25, 46, 4 }, { 47, 5, 26 }, { 6, 27, 48 }, { 28, 49, 7 },
        { 50, 8, 29 }, { 9, 30, 51 }, { 31, 52, 10 }, { 53, 11, 32 },
        { 12, 33, 54 }, { 34, 55, 13 }, { 56, 14, 35 }, { 15, 36, 57 },
        { 37, 58, 16 }, { 59, 17, 38 }, { 18, 39, 60 }, { 40, 61, 19 },
        { 62, 20, 41 },
    };
    char* p = out + pos;
    for (int i = 0; i < 21; i++) {
        p = crypt_to64(p,
                       ((uint32_t)md[perm[i][0]] << 16)
                           | ((uint32_t)md[perm[i][1]] << 8)
                           | (uint32_t)md[perm[i][2]],
                       4);
    }
    p = crypt_to64(p, md[63], 2);
    *p = '\0';

    neva_secure_clear(&ctx, sizeof(ctx));
    neva_secure_clear(md, sizeof(md));
    neva_secure_clear(kmd, sizeof(kmd));
    neva_secure_clear(smd, sizeof(smd));
    return 0;
}

int authd_verify_sha_crypt(const char* password, const char* hash,
                           size_t hash_len) {
    if (!password || !hash || hash_len < 4U || hash_len >= 160U) return -1;
    char setting[160];
    memcpy(setting, hash, hash_len);
    setting[hash_len] = '\0';

    char computed[160];
    int rc;
    if (setting[0] == '$' && setting[1] == '6' && setting[2] == '$') {
        rc = sha512_crypt_hash(password, setting, computed, sizeof(computed));
    } else if (setting[0] == '$' && setting[1] == '5' && setting[2] == '$') {
        rc = sha256_crypt_hash(password, setting, computed, sizeof(computed));
    } else {
        rc = -1;
    }

    int ok = (rc == 0 && strlen(computed) == hash_len
              && neva_constant_time_equal((const uint8_t*)computed,
                                          (const uint8_t*)setting, hash_len));
    neva_secure_clear(setting, sizeof(setting));
    neva_secure_clear(computed, sizeof(computed));
    return ok ? 0 : -1;
}

int authd_pbkdf2_sha256(const uint8_t* password, size_t password_len,
                        const uint8_t* salt, size_t salt_len,
                        uint32_t iterations, uint8_t out[32]) {
    if ((!password && password_len > 0) || (!salt && salt_len > 0)
        || iterations == 0 || !out) {
        return -1;
    }
    uint8_t key_block[64];
    memset(key_block, 0, sizeof(key_block));
    if (password_len <= 64U) {
        if (password_len > 0) memcpy(key_block, password, password_len);
    } else {
        struct CryptSha256 kctx;
        crypt_sha256_init(&kctx);
        crypt_sha256_update(&kctx, password, password_len);
        crypt_sha256_sum(&kctx, key_block);
        neva_secure_clear(&kctx, sizeof(kctx));
    }

    // Precompute HMAC ipad and opad SHA-256 midstates once (2x fewer blocks).
    uint8_t pad[64];
    struct CryptSha256 ipad_ctx;
    struct CryptSha256 opad_ctx;
    for (size_t i = 0; i < 64U; i++) pad[i] = key_block[i] ^ 0x36U;
    crypt_sha256_init(&ipad_ctx);
    crypt_sha256_update(&ipad_ctx, pad, 64U);
    for (size_t i = 0; i < 64U; i++) pad[i] = key_block[i] ^ 0x5cU;
    crypt_sha256_init(&opad_ctx);
    crypt_sha256_update(&opad_ctx, pad, 64U);

    // U_1 = HMAC(password, salt || INT(1)).
    struct CryptSha256 ctx = ipad_ctx;
    if (salt_len > 0) crypt_sha256_update(&ctx, salt, salt_len);
    static const uint8_t int1[4] = { 0, 0, 0, 1 };
    crypt_sha256_update(&ctx, int1, sizeof(int1));
    uint8_t inner_md[32];
    crypt_sha256_sum(&ctx, inner_md);

    uint32_t inner_w[8];
    uint32_t u_w[8];
    uint32_t t_w[8];
    for (int i = 0; i < 8; i++) inner_w[i] = load_be32(inner_md + (size_t)i * 4U);
    sha256_compress_fixed96(opad_ctx.h, inner_w, u_w);
    for (int i = 0; i < 8; i++) t_w[i] = u_w[i];

    for (uint32_t iter = 1U; iter < iterations; iter++) {
        sha256_compress_fixed96(ipad_ctx.h, u_w, inner_w);
        sha256_compress_fixed96(opad_ctx.h, inner_w, u_w);
        for (int j = 0; j < 8; j++) t_w[j] ^= u_w[j];
    }

    for (int i = 0; i < 8; i++) {
        store_be32(out + (size_t)i * 4U, t_w[i]);
    }

    neva_secure_clear(key_block, sizeof(key_block));
    neva_secure_clear(pad, sizeof(pad));
    neva_secure_clear(&ipad_ctx, sizeof(ipad_ctx));
    neva_secure_clear(&opad_ctx, sizeof(opad_ctx));
    neva_secure_clear(&ctx, sizeof(ctx));
    neva_secure_clear(inner_md, sizeof(inner_md));
    neva_secure_clear(inner_w, sizeof(inner_w));
    neva_secure_clear(u_w, sizeof(u_w));
    neva_secure_clear(t_w, sizeof(t_w));
    return 0;
}
