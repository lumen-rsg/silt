#include "zlib.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

static int check_version(void) {
    const char* ver = zlibVersion();
    if (!ver || strcmp(ver, ZLIB_VERSION) != 0 || strcmp(ver, "1.3.1") != 0) {
        return 1;
    }
    printf("M4A_VERSION: PASS (%s)\n", ver);
    return 0;
}

static int check_checksums(void) {
    const Bytef* crc_vec = (const Bytef*)"123456789";
    uLong c = crc32(0L, Z_NULL, 0);
    c = crc32(c, crc_vec, 9);
    if (c != 0xCBF43926UL) return 1;

    uLong c1 = crc32(0L, crc_vec, 4);
    uLong c2 = crc32(0L, crc_vec + 4, 5);
    if (crc32_combine(c1, c2, 5) != c) return 2;

    const Bytef* adl_vec = (const Bytef*)"Wikipedia";
    uLong a = adler32(0L, Z_NULL, 0);
    a = adler32(a, adl_vec, 9);
    if (a != 0x11E60398UL) return 3;

    uLong a1 = adler32(adler32(0L, Z_NULL, 0), adl_vec, 4);
    uLong a2 = adler32(adler32(0L, Z_NULL, 0), adl_vec + 4, 5);
    if (adler32_combine(a1, a2, 5) != a) return 4;

    printf("M4A_CHECKSUM: PASS\n");
    return 0;
}

static int roundtrip_buf(const uint8_t* src, size_t len, int level, int expect_shrink) {
    uLong bound = compressBound((uLong)len);
    uint8_t* comp = malloc(bound);
    uint8_t* out = malloc(len > 0 ? len : 1);
    if (!comp || !out) {
        free(comp);
        free(out);
        return -1;
    }

    uLong comp_len = bound;
    if (compress2(comp, &comp_len, (const Bytef*)src, (uLong)len, level) != Z_OK) {
        free(comp);
        free(out);
        return -2;
    }
    if (expect_shrink && comp_len >= len) {
        free(comp);
        free(out);
        return -3;
    }

    uLong out_len = (uLong)len;
    if (uncompress(out, &out_len, comp, comp_len) != Z_OK
        || out_len != (uLong)len
        || (len > 0 && memcmp(out, src, len) != 0)) {
        free(comp);
        free(out);
        return -4;
    }

    if (len >= 16) {
        uLong tiny_len = 4;
        if (uncompress(out, &tiny_len, comp, comp_len) != Z_BUF_ERROR) {
            free(comp);
            free(out);
            return -5;
        }
        comp[comp_len / 2] ^= 0x5AU;
        out_len = (uLong)len;
        if (uncompress(out, &out_len, comp, comp_len) != Z_DATA_ERROR) {
            free(comp);
            free(out);
            return -6;
        }
    }

    free(comp);
    free(out);
    return 0;
}

static int check_oneshot(void) {
    const char* text = "Silt OS M4a zlib 1.3.1 one-shot compression verification!";
    if (roundtrip_buf((const uint8_t*)"", 0, Z_DEFAULT_COMPRESSION, 0) != 0) return 1;
    if (roundtrip_buf((const uint8_t*)text, strlen(text), Z_BEST_COMPRESSION, 0) != 0) return 2;

    size_t comp_size = 32768U;
    uint8_t* pattern = malloc(comp_size);
    if (!pattern) return 3;
    for (size_t i = 0; i < comp_size; i++) {
        pattern[i] = (uint8_t)("OpenSSH-on-Neva-and-Silt-"[i % 25U]);
    }
    int rc = roundtrip_buf(pattern, comp_size, Z_DEFAULT_COMPRESSION, 1);
    free(pattern);
    if (rc != 0) return 4;

    size_t rand_size = 16384U;
    uint8_t* rnd = malloc(rand_size);
    if (!rnd) return 5;
    size_t filled = 0;
    while (filled < rand_size) {
        ssize_t n = getrandom(rnd + filled, rand_size - filled, 0);
        if (n <= 0) {
            free(rnd);
            return 6;
        }
        filled += (size_t)n;
    }
    rc = roundtrip_buf(rnd, rand_size, Z_BEST_SPEED, 0);
    free(rnd);
    if (rc != 0) return 7;

    printf("M4A_ONESHOT: PASS\n");
    return 0;
}

static int check_stream_sync_flush(void) {
    z_stream def;
    z_stream inf;
    memset(&def, 0, sizeof(def));
    memset(&inf, 0, sizeof(inf));
    if (deflateInit(&def, 6) != Z_OK) return 1;
    if (inflateInit(&inf) != Z_OK) {
        (void)deflateEnd(&def);
        return 2;
    }

    uint8_t wire[1024];
    uint8_t plain[512];
    size_t total_in = 0;
    size_t total_out = 0;
    for (int pkt = 0; pkt < 16; pkt++) {
        char msg[256];
        int mlen = snprintf(msg, sizeof(msg),
                            "SSH2_MSG_CHANNEL_DATA pkt=%02d stream=zlib@openssh.com "
                            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                            pkt);
        if (mlen <= 0 || mlen >= (int)sizeof(msg)) {
            (void)deflateEnd(&def);
            (void)inflateEnd(&inf);
            return 3;
        }

        def.next_in = (Bytef*)msg;
        def.avail_in = (uInt)mlen;
        def.next_out = wire;
        def.avail_out = sizeof(wire);
        if (deflate(&def, Z_SYNC_FLUSH) != Z_OK || def.avail_in != 0) {
            (void)deflateEnd(&def);
            (void)inflateEnd(&inf);
            return 4;
        }
        uInt clen = (uInt)(sizeof(wire) - def.avail_out);
        total_in += (size_t)mlen;
        total_out += (size_t)clen;

        inf.next_in = wire;
        inf.avail_in = clen;
        inf.next_out = plain;
        inf.avail_out = sizeof(plain);
        if (inflate(&inf, Z_SYNC_FLUSH) != Z_OK || inf.avail_in != 0) {
            (void)deflateEnd(&def);
            (void)inflateEnd(&inf);
            return 5;
        }
        uInt dlen = (uInt)(sizeof(plain) - inf.avail_out);
        if (dlen != (uInt)mlen || memcmp(plain, msg, (size_t)mlen) != 0) {
            (void)deflateEnd(&def);
            (void)inflateEnd(&inf);
            return 6;
        }
    }

    (void)deflateEnd(&def);
    (void)inflateEnd(&inf);
    if (total_out >= total_in) return 7;
    printf("M4A_STREAM_SYNC_FLUSH: PASS (%zu->%zu)\n", total_in, total_out);
    return 0;
}

static int check_raw_and_gzip(void) {
    const int windows[2] = { -15, 15 + 16 };
    const char* msg = "raw-deflate-and-gzip-framing-check-0123456789-repeated-repeated";
    uInt mlen = (uInt)strlen(msg);
    uint8_t wire[512];
    uint8_t plain[256];

    for (int i = 0; i < 2; i++) {
        z_stream d;
        z_stream inf;
        memset(&d, 0, sizeof(d));
        memset(&inf, 0, sizeof(inf));
        if (deflateInit2(&d, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                         windows[i], 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            return 1;
        }
        d.next_in = (Bytef*)msg;
        d.avail_in = mlen;
        d.next_out = wire;
        d.avail_out = sizeof(wire);
        if (deflate(&d, Z_FINISH) != Z_STREAM_END) {
            (void)deflateEnd(&d);
            return 2;
        }
        uInt clen = (uInt)(sizeof(wire) - d.avail_out);
        (void)deflateEnd(&d);

        if (inflateInit2(&inf, windows[i]) != Z_OK) return 3;
        inf.next_in = wire;
        inf.avail_in = clen;
        inf.next_out = plain;
        inf.avail_out = sizeof(plain);
        if (inflate(&inf, Z_FINISH) != Z_STREAM_END) {
            (void)inflateEnd(&inf);
            return 4;
        }
        uInt dlen = (uInt)(sizeof(plain) - inf.avail_out);
        (void)inflateEnd(&inf);
        if (dlen != mlen || memcmp(plain, msg, mlen) != 0) return 5;
    }

    const char* err = zError(Z_DATA_ERROR);
    if (!err || err[0] == '\0') return 6;
    printf("M4A_RAW_AND_GZIP: PASS\n");
    return 0;
}

static int cmd_deflate_hex(const char* text) {
    uLong len = (uLong)strlen(text);
    uLong bound = compressBound(len);
    uint8_t* out = malloc(bound);
    if (!out) return 1;
    uLong out_len = bound;
    if (compress2(out, &out_len, (const Bytef*)text, len, Z_DEFAULT_COMPRESSION) != Z_OK) {
        free(out);
        return 2;
    }
    for (uLong i = 0; i < out_len; i++) {
        printf("%02x", out[i]);
    }
    printf("\n");
    free(out);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "deflate-hex") == 0) {
        return cmd_deflate_hex(argv[2]);
    }
    if (argc < 2 || strcmp(argv[1], "all") == 0) {
        if (check_version() != 0) { printf("M4A_VERSION: FAIL\n"); return 1; }
        if (check_checksums() != 0) { printf("M4A_CHECKSUM: FAIL\n"); return 1; }
        if (check_oneshot() != 0) { printf("M4A_ONESHOT: FAIL\n"); return 1; }
        if (check_stream_sync_flush() != 0) { printf("M4A_STREAM_SYNC_FLUSH: FAIL\n"); return 1; }
        if (check_raw_and_gzip() != 0) { printf("M4A_RAW_AND_GZIP: FAIL\n"); return 1; }
        printf("M4A_ALL: PASS\n");
        return 0;
    }
    fprintf(stderr, "usage: check-m4a [all | deflate-hex <text>]\n");
    return 1;
}
