#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/curve25519.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check_version(void) {
    const char* ver = OpenSSL_version(OPENSSL_VERSION);
    if (!ver || strstr(ver, "LibreSSL 4.4.1") == NULL) return 1;
    printf("M4B_VERSION: PASS (%s)\n", ver);
    return 0;
}

static int check_rand(void) {
    if (RAND_status() != 1) return 1;
    uint8_t a[32];
    uint8_t b[32];
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));
    if (RAND_bytes(a, sizeof(a)) != 1) return 2;
    if (RAND_bytes(b, sizeof(b)) != 1) return 3;
    if (memcmp(a, b, sizeof(a)) == 0) return 4;
    uint8_t zero[32];
    memset(zero, 0, sizeof(zero));
    if (memcmp(a, zero, sizeof(a)) == 0 || memcmp(b, zero, sizeof(b)) == 0) return 5;
    printf("M4B_RAND: PASS\n");
    return 0;
}

static int digest_eq(const EVP_MD* md, const void* msg, size_t mlen,
                     const uint8_t* expected, size_t elen) {
    uint8_t out[EVP_MAX_MD_SIZE];
    unsigned int olen = 0;
    if (EVP_Digest(msg, mlen, out, &olen, md, NULL) != 1) return 0;
    return olen == elen && memcmp(out, expected, elen) == 0;
}

static int check_digest_hmac(void) {
    static const uint8_t sha1_abc[20] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
        0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d,
    };
    static const uint8_t sha256_abc[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    static const uint8_t sha512_abc[64] = {
        0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba,
        0xcc, 0x41, 0x73, 0x49, 0xae, 0x20, 0x41, 0x31,
        0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2,
        0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a,
        0x21, 0x92, 0x99, 0x2a, 0x27, 0x4f, 0xc1, 0xa8,
        0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd,
        0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8, 0x0e,
        0x2a, 0x9a, 0xc9, 0x4f, 0xa5, 0x4c, 0xa4, 0x9f,
    };
    if (!digest_eq(EVP_sha1(), "abc", 3, sha1_abc, sizeof(sha1_abc))) return 1;
    if (!digest_eq(EVP_sha256(), "abc", 3, sha256_abc, sizeof(sha256_abc))) return 2;
    if (!digest_eq(EVP_sha512(), "abc", 3, sha512_abc, sizeof(sha512_abc))) return 3;

    // RFC 4231 Test Case 1: Key = 0x0b * 20, Data = "Hi There"
    uint8_t key1[20];
    memset(key1, 0x0b, sizeof(key1));
    static const uint8_t hmac1[32] = {
        0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53,
        0x5c, 0xa8, 0xaf, 0xce, 0xaf, 0x0b, 0xf1, 0x2b,
        0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83, 0x3d, 0xa7,
        0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7,
    };
    uint8_t out[EVP_MAX_MD_SIZE];
    unsigned int olen = 0;
    if (!HMAC(EVP_sha256(), key1, sizeof(key1),
              (const unsigned char*)"Hi There", 8, out, &olen)
        || olen != 32 || memcmp(out, hmac1, 32) != 0) {
        return 4;
    }

    // RFC 4231 Test Case 2: Key = "Jefe", Data = "what do ya want for nothing?"
    static const uint8_t hmac2[32] = {
        0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e,
        0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
        0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83,
        0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43,
    };
    const char* msg2 = "what do ya want for nothing?";
    if (!HMAC(EVP_sha256(), "Jefe", 4,
              (const unsigned char*)msg2, strlen(msg2), out, &olen)
        || olen != 32 || memcmp(out, hmac2, 32) != 0) {
        return 5;
    }

    printf("M4B_DIGEST_HMAC: PASS\n");
    return 0;
}

static int check_aead(const EVP_CIPHER* cipher, size_t iv_len) {
    uint8_t key[32];
    uint8_t iv[16];
    for (size_t i = 0; i < sizeof(key); i++) key[i] = (uint8_t)(0x10U + i);
    for (size_t i = 0; i < iv_len; i++) iv[i] = (uint8_t)(0x80U + i);

    const char* aad = "ssh-aead-aad";
    const char* pt = "OpenSSH AEAD payload over LibreSSL 4.4.1 on Silt OS";
    int ptlen = (int)strlen(pt);
    uint8_t ct[128];
    uint8_t dec[128];
    uint8_t tag[16];

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -1;

    int len = 0;
    int ctlen = 0;
    if (EVP_EncryptInit_ex(ctx, cipher, NULL, NULL, NULL) != 1
        || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, (int)iv_len, NULL) != 1
        || EVP_EncryptInit_ex(ctx, NULL, NULL, key, iv) != 1
        || EVP_EncryptUpdate(ctx, NULL, &len, (const uint8_t*)aad, (int)strlen(aad)) != 1
        || EVP_EncryptUpdate(ctx, ct, &len, (const uint8_t*)pt, ptlen) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -2;
    }
    ctlen = len;
    if (EVP_EncryptFinal_ex(ctx, ct + ctlen, &len) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -3;
    }
    ctlen += len;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, tag) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -4;
    }
    EVP_CIPHER_CTX_free(ctx);

    ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -5;
    int declen = 0;
    if (EVP_DecryptInit_ex(ctx, cipher, NULL, NULL, NULL) != 1
        || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, (int)iv_len, NULL) != 1
        || EVP_DecryptInit_ex(ctx, NULL, NULL, key, iv) != 1
        || EVP_DecryptUpdate(ctx, NULL, &len, (const uint8_t*)aad, (int)strlen(aad)) != 1
        || EVP_DecryptUpdate(ctx, dec, &len, ct, ctlen) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -6;
    }
    declen = len;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, tag) != 1
        || EVP_DecryptFinal_ex(ctx, dec + declen, &len) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -7;
    }
    declen += len;
    if (declen != ptlen || memcmp(dec, pt, (size_t)ptlen) != 0) {
        EVP_CIPHER_CTX_free(ctx);
        return -8;
    }

    // Tamper 1 bit of ciphertext and verify tag failure
    ct[0] ^= 0x01;
    if (EVP_DecryptInit_ex(ctx, cipher, NULL, NULL, NULL) != 1
        || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, (int)iv_len, NULL) != 1
        || EVP_DecryptInit_ex(ctx, NULL, NULL, key, iv) != 1
        || EVP_DecryptUpdate(ctx, NULL, &len, (const uint8_t*)aad, (int)strlen(aad)) != 1
        || EVP_DecryptUpdate(ctx, dec, &len, ct, ctlen) != 1
        || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, tag) != 1
        || EVP_DecryptFinal_ex(ctx, dec + len, &len) > 0) {
        EVP_CIPHER_CTX_free(ctx);
        return -9;
    }
    EVP_CIPHER_CTX_free(ctx);
    return 0;
}

static int check_ciphers(void) {
    // AES-256-CTR round-trip
    uint8_t key[32];
    uint8_t iv[16];
    for (size_t i = 0; i < 32; i++) key[i] = (uint8_t)i;
    for (size_t i = 0; i < 16; i++) iv[i] = (uint8_t)(0x40U + i);
    const char* pt = "AES-256-CTR SSH transport cipher check";
    int ptlen = (int)strlen(pt);
    uint8_t ct[64];
    uint8_t dec[64];

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return 1;
    int len = 0;
    int total = 0;
    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_ctr(), NULL, key, iv) != 1
        || EVP_EncryptUpdate(ctx, ct, &len, (const uint8_t*)pt, ptlen) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return 2;
    }
    total = len;
    if (EVP_EncryptFinal_ex(ctx, ct + total, &len) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return 3;
    }
    total += len;
    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_ctr(), NULL, key, iv) != 1
        || EVP_DecryptUpdate(ctx, dec, &len, ct, total) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return 4;
    }
    int dtotal = len;
    if (EVP_DecryptFinal_ex(ctx, dec + dtotal, &len) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return 5;
    }
    dtotal += len;
    EVP_CIPHER_CTX_free(ctx);
    if (dtotal != ptlen || memcmp(dec, pt, (size_t)ptlen) != 0) return 6;

    if (check_aead(EVP_aes_256_gcm(), 12) != 0) return 7;
    if (check_aead(EVP_chacha20_poly1305(), 12) != 0) return 8;

    printf("M4B_CIPHER: PASS\n");
    return 0;
}

static int check_curve25519(void) {
    // RFC 8032 Section 7.1 Test Vector 1 (empty message)
    static const uint8_t sk1[32] = {
        0x9d, 0x61, 0xb1, 0x9d, 0xef, 0xfd, 0x5a, 0x60,
        0xba, 0x84, 0x4a, 0xf4, 0x92, 0xec, 0x2c, 0xc4,
        0x44, 0x49, 0xc5, 0x69, 0x7b, 0x32, 0x69, 0x19,
        0x70, 0x3b, 0xac, 0x03, 0x1c, 0xae, 0x7f, 0x60,
    };
    static const uint8_t pk1[32] = {
        0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7,
        0xd5, 0x4b, 0xfe, 0xd3, 0xc9, 0x64, 0x07, 0x3a,
        0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6, 0x23, 0x25,
        0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a,
    };
    static const uint8_t sig1[64] = {
        0xe5, 0x56, 0x43, 0x00, 0xc3, 0x60, 0xac, 0x72,
        0x90, 0x86, 0xe2, 0xcc, 0x80, 0x6e, 0x82, 0x8a,
        0x84, 0x87, 0x7f, 0x1e, 0xb8, 0xe5, 0xd9, 0x74,
        0xd8, 0x73, 0xe0, 0x65, 0x22, 0x49, 0x01, 0x55,
        0x5f, 0xb8, 0x82, 0x15, 0x90, 0xa3, 0x3b, 0xac,
        0xc6, 0x1e, 0x39, 0x70, 0x1c, 0xf9, 0xb4, 0x6b,
        0xd2, 0x5b, 0xf5, 0xf0, 0x59, 0x5b, 0xbe, 0x24,
        0x65, 0x51, 0x41, 0x43, 0x8e, 0x7a, 0x10, 0x0b,
    };
    uint8_t out_sig[64];
    if (ED25519_sign(out_sig, (const uint8_t*)"", 0, pk1, sk1) != 1
        || memcmp(out_sig, sig1, 64) != 0) {
        return 1;
    }
    if (ED25519_verify((const uint8_t*)"", 0, sig1, pk1) != 1) return 2;
    out_sig[0] ^= 0x01;
    if (ED25519_verify((const uint8_t*)"", 0, out_sig, pk1) != 0) return 3;

    // X25519 key agreement
    uint8_t alice_pub[32];
    uint8_t alice_priv[32];
    uint8_t bob_pub[32];
    uint8_t bob_priv[32];
    uint8_t shared_a[32];
    uint8_t shared_b[32];
    X25519_keypair(alice_pub, alice_priv);
    X25519_keypair(bob_pub, bob_priv);
    if (X25519(shared_a, alice_priv, bob_pub) != 1
        || X25519(shared_b, bob_priv, alice_pub) != 1
        || memcmp(shared_a, shared_b, 32) != 0) {
        return 4;
    }

    printf("M4B_CURVE25519: PASS\n");
    return 0;
}

static EVP_PKEY* gen_ec_p256(void) {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    if (!pctx) return NULL;
    EVP_PKEY* pkey = NULL;
    if (EVP_PKEY_keygen_init(pctx) != 1
        || EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) != 1
        || EVP_PKEY_keygen(pctx, &pkey) != 1) {
        EVP_PKEY_free(pkey);
        pkey = NULL;
    }
    EVP_PKEY_CTX_free(pctx);
    return pkey;
}

static int check_ecdsa_ecdh(void) {
    EVP_PKEY* alice = gen_ec_p256();
    EVP_PKEY* bob = gen_ec_p256();
    if (!alice || !bob) {
        EVP_PKEY_free(alice);
        EVP_PKEY_free(bob);
        return 1;
    }

    // ECDSA P-256 sign/verify
    const char* msg = "ecdsa-sha2-nistp256-message";
    uint8_t sig[128];
    size_t siglen = sizeof(sig);
    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    if (!mctx
        || EVP_DigestSignInit(mctx, NULL, EVP_sha256(), NULL, alice) != 1
        || EVP_DigestSignUpdate(mctx, msg, strlen(msg)) != 1
        || EVP_DigestSignFinal(mctx, sig, &siglen) != 1) {
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(alice);
        EVP_PKEY_free(bob);
        return 2;
    }
    if (EVP_DigestVerifyInit(mctx, NULL, EVP_sha256(), NULL, alice) != 1
        || EVP_DigestVerifyUpdate(mctx, msg, strlen(msg)) != 1
        || EVP_DigestVerifyFinal(mctx, sig, siglen) != 1) {
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(alice);
        EVP_PKEY_free(bob);
        return 3;
    }
    sig[siglen - 1] ^= 0x01;
    if (EVP_DigestVerifyInit(mctx, NULL, EVP_sha256(), NULL, alice) != 1
        || EVP_DigestVerifyUpdate(mctx, msg, strlen(msg)) != 1
        || EVP_DigestVerifyFinal(mctx, sig, siglen) == 1) {
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(alice);
        EVP_PKEY_free(bob);
        return 4;
    }
    EVP_MD_CTX_free(mctx);

    // ECDH P-256 key agreement
    uint8_t sec_a[64];
    uint8_t sec_b[64];
    size_t len_a = sizeof(sec_a);
    size_t len_b = sizeof(sec_b);
    EVP_PKEY_CTX* dctx_a = EVP_PKEY_CTX_new(alice, NULL);
    EVP_PKEY_CTX* dctx_b = EVP_PKEY_CTX_new(bob, NULL);
    if (!dctx_a || !dctx_b
        || EVP_PKEY_derive_init(dctx_a) != 1
        || EVP_PKEY_derive_set_peer(dctx_a, bob) != 1
        || EVP_PKEY_derive(dctx_a, sec_a, &len_a) != 1
        || EVP_PKEY_derive_init(dctx_b) != 1
        || EVP_PKEY_derive_set_peer(dctx_b, alice) != 1
        || EVP_PKEY_derive(dctx_b, sec_b, &len_b) != 1
        || len_a != len_b || memcmp(sec_a, sec_b, len_a) != 0) {
        EVP_PKEY_CTX_free(dctx_a);
        EVP_PKEY_CTX_free(dctx_b);
        EVP_PKEY_free(alice);
        EVP_PKEY_free(bob);
        return 5;
    }
    EVP_PKEY_CTX_free(dctx_a);
    EVP_PKEY_CTX_free(dctx_b);
    EVP_PKEY_free(alice);
    EVP_PKEY_free(bob);

    printf("M4B_ECDSA_ECDH: PASS\n");
    return 0;
}

static int check_rsa_bn_pem(void) {
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (!pctx) return 1;
    EVP_PKEY* rsa_key = NULL;
    if (EVP_PKEY_keygen_init(pctx) != 1
        || EVP_PKEY_CTX_set_rsa_keygen_bits(pctx, 2048) != 1
        || EVP_PKEY_keygen(pctx, &rsa_key) != 1) {
        EVP_PKEY_CTX_free(pctx);
        EVP_PKEY_free(rsa_key);
        return 2;
    }
    EVP_PKEY_CTX_free(pctx);

    BIO* mem = BIO_new(BIO_s_mem());
    if (!mem || PEM_write_bio_PrivateKey(mem, rsa_key, NULL, NULL, 0, NULL, NULL) != 1) {
        BIO_free(mem);
        EVP_PKEY_free(rsa_key);
        return 3;
    }
    EVP_PKEY* reloaded = PEM_read_bio_PrivateKey(mem, NULL, NULL, NULL);
    BIO_free(mem);
    EVP_PKEY_free(rsa_key);
    if (!reloaded) return 4;

    const char* msg = "rsa-sha2-256-openssh-key-check";
    uint8_t sig[512];
    size_t siglen = sizeof(sig);
    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    if (!mctx
        || EVP_DigestSignInit(mctx, NULL, EVP_sha256(), NULL, reloaded) != 1
        || EVP_DigestSignUpdate(mctx, msg, strlen(msg)) != 1
        || EVP_DigestSignFinal(mctx, sig, &siglen) != 1
        || EVP_DigestVerifyInit(mctx, NULL, EVP_sha256(), NULL, reloaded) != 1
        || EVP_DigestVerifyUpdate(mctx, msg, strlen(msg)) != 1
        || EVP_DigestVerifyFinal(mctx, sig, siglen) != 1) {
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(reloaded);
        return 5;
    }
    EVP_MD_CTX_free(mctx);
    EVP_PKEY_free(reloaded);

    ERR_clear_error();
    printf("M4B_RSA_BN: PASS\n");
    return 0;
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    if (check_version() != 0) { printf("M4B_VERSION: FAIL\n"); return 1; }
    if (check_rand() != 0) { printf("M4B_RAND: FAIL\n"); return 1; }
    if (check_digest_hmac() != 0) { printf("M4B_DIGEST_HMAC: FAIL\n"); return 1; }
    if (check_ciphers() != 0) { printf("M4B_CIPHER: FAIL\n"); return 1; }
    if (check_curve25519() != 0) { printf("M4B_CURVE25519: FAIL\n"); return 1; }
    if (check_ecdsa_ecdh() != 0) { printf("M4B_ECDSA_ECDH: FAIL\n"); return 1; }
    if (check_rsa_bn_pem() != 0) { printf("M4B_RSA_BN: FAIL\n"); return 1; }
    printf("M4B_ALL: PASS\n");
    return 0;
}
