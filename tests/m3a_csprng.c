#define NEVA_HOST_TEST 1
#include "../../neva-microkernel/core/prng.c"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_rfc8439_block_vector(void) {
    // RFC 8439 Section 2.3.2 test vector
    static const uint8_t key[32] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    };
    static const uint8_t nonce[12] = {
        0x00, 0x00, 0x00, 0x09,
        0x00, 0x00, 0x00, 0x4a,
        0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t expected[64] = {
        0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15,
        0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4,
        0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03,
        0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e,
        0xd2, 0x82, 0x64, 0x46, 0x07, 0x9f, 0xaa, 0x09,
        0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
        0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9,
        0xcb, 0xd0, 0x83, 0xe8, 0xa2, 0x50, 0x3c, 0x4e,
    };
    uint8_t out[64];
    chacha20_block(key, 1U, nonce, out);
    assert(memcmp(out, expected, sizeof(expected)) == 0);
}

static void test_fast_key_erasure_and_lengths(void) {
    prng_seed(0x0123456789ABCDEFULL);
    assert((prng_entropy_status() & NEVA_ENTROPY_STATUS_READY) != 0);

    uint8_t prev_key[32];
    memcpy(prev_key, g_key, sizeof(prev_key));

    uint8_t a[64], b[64];
    assert(prng_fill_bytes(a, sizeof(a)) == 0);
    assert(memcmp(prev_key, g_key, sizeof(prev_key)) != 0);
    assert(prng_fill_bytes(b, sizeof(b)) == 0);
    assert(memcmp(a, b, sizeof(a)) != 0);

    static const size_t lengths[] = { 0, 1, 7, 31, 32, 33, 64, 100, 256, 1000 };
    uint8_t buf[1000];
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        size_t len = lengths[i];
        memset(buf, 0xAA, sizeof(buf));
        assert(prng_fill_bytes(buf, len) == 0);
        if (len > 0) {
            int any_non_aa = 0;
            for (size_t j = 0; j < len; j++) {
                if (buf[j] != 0xAA) any_non_aa = 1;
            }
            assert(any_non_aa);
        }
        for (size_t j = len; j < sizeof(buf); j++) {
            assert(buf[j] == 0xAA);
        }
    }
    assert(prng_fill_bytes(NULL, 16) == -1);
    assert(prng_fill_bytes(NULL, 0) == 0);

    uint64_t r1 = prng_next();
    uint64_t r2 = prng_next();
    assert(r1 != r2);

    static const uint8_t extra[19] = "neva-silt-entropy!";
    prng_mix_entropy(extra, sizeof(extra));
    uint64_t r3 = prng_next();
    assert(r3 != r2);
}

int main(void) {
    test_rfc8439_block_vector();
    test_fast_key_erasure_and_lengths();
    puts("m3a_csprng: PASS");
    return 0;
}
