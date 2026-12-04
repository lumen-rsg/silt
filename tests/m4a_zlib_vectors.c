#include "zlib.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int expect(int cond, const char* msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 1;
    }
    return 0;
}

static int test_versions_and_checksums(void) {
    int failed = 0;
    failed += expect(strcmp(zlibVersion(), ZLIB_VERSION) == 0, "zlibVersion matches header");
    failed += expect(strcmp(zlibVersion(), "1.3.1") == 0, "zlibVersion is 1.3.1");

    const Bytef* crc_vec = (const Bytef*)"123456789";
    uLong c = crc32(0L, Z_NULL, 0);
    c = crc32(c, crc_vec, 9);
    failed += expect(c == 0xCBF43926UL, "RFC 1952 CRC32 vector 123456789");

    uLong c1 = crc32(0L, crc_vec, 4);
    uLong c2 = crc32(0L, crc_vec + 4, 5);
    failed += expect(crc32_combine(c1, c2, 5) == c, "crc32_combine matches");

    const Bytef* adl_vec = (const Bytef*)"Wikipedia";
    uLong a = adler32(0L, Z_NULL, 0);
    a = adler32(a, adl_vec, 9);
    failed += expect(a == 0x11E60398UL, "RFC 1950 Adler-32 vector Wikipedia");

    uLong a1 = adler32(adler32(0L, Z_NULL, 0), adl_vec, 4);
    uLong a2 = adler32(adler32(0L, Z_NULL, 0), adl_vec + 4, 5);
    failed += expect(adler32_combine(a1, a2, 5) == a, "adler32_combine matches");
    return failed;
}

static int test_oneshot_and_errors(void) {
    int failed = 0;
    const char* sample = "The quick brown fox jumps over the lazy dog. OpenSSH zlib 1.3.1!";
    uLong src_len = (uLong)strlen(sample);
    uLong bound = compressBound(src_len);
    Bytef* comp = malloc(bound);
    Bytef* out = malloc(src_len + 16);
    failed += expect(comp != NULL && out != NULL, "oneshot alloc");
    if (!comp || !out) {
        free(comp);
        free(out);
        return failed;
    }

    uLong comp_len = bound;
    failed += expect(compress2(comp, &comp_len, (const Bytef*)sample, src_len,
                               Z_BEST_COMPRESSION) == Z_OK,
                     "compress2");
    uLong out_len = src_len + 16;
    failed += expect(uncompress(out, &out_len, comp, comp_len) == Z_OK
                     && out_len == src_len && memcmp(out, sample, src_len) == 0,
                     "uncompress round-trip");

    uLong tiny_len = 4;
    failed += expect(uncompress(out, &tiny_len, comp, comp_len) == Z_BUF_ERROR,
                     "undersized output returns Z_BUF_ERROR");

    comp[comp_len / 2] ^= 0x55;
    out_len = src_len + 16;
    failed += expect(uncompress(out, &out_len, comp, comp_len) == Z_DATA_ERROR,
                     "corrupted stream returns Z_DATA_ERROR");

    free(comp);
    free(out);
    return failed;
}

static int test_sync_flush_and_framing(void) {
    int failed = 0;
    z_stream def = { 0 };
    z_stream inf = { 0 };
    failed += expect(deflateInit(&def, 6) == Z_OK, "deflateInit");
    failed += expect(inflateInit(&inf) == Z_OK, "inflateInit");

    Bytef wire[1024];
    Bytef plain[512];
    for (int pkt = 0; pkt < 16; pkt++) {
        char msg[256];
        int mlen = snprintf(msg, sizeof(msg),
                            "SSH2_MSG_CHANNEL_DATA pkt=%02d payload=aaaaaaaaaaaaaaaaaaaa", pkt);
        def.next_in = (Bytef*)msg;
        def.avail_in = (uInt)mlen;
        def.next_out = wire;
        def.avail_out = sizeof(wire);
        failed += expect(deflate(&def, Z_SYNC_FLUSH) == Z_OK && def.avail_in == 0,
                         "deflate Z_SYNC_FLUSH");
        uInt clen = (uInt)(sizeof(wire) - def.avail_out);

        inf.next_in = wire;
        inf.avail_in = clen;
        inf.next_out = plain;
        inf.avail_out = sizeof(plain);
        failed += expect(inflate(&inf, Z_SYNC_FLUSH) == Z_OK && inf.avail_in == 0,
                         "inflate Z_SYNC_FLUSH");
        uInt dlen = (uInt)(sizeof(plain) - inf.avail_out);
        failed += expect(dlen == (uInt)mlen && memcmp(plain, msg, (size_t)mlen) == 0,
                         "sync-flush packet round-trip");
    }
    (void)deflateEnd(&def);
    (void)inflateEnd(&inf);

    // Raw deflate (-15) and gzip (15+16)
    const int windows[2] = { -15, 15 + 16 };
    for (int w = 0; w < 2; w++) {
        const char* text = "framing-check-raw-and-gzip-payload-0123456789";
        uInt tlen = (uInt)strlen(text);
        z_stream d = { 0 };
        z_stream i = { 0 };
        failed += expect(deflateInit2(&d, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                                      windows[w], 8, Z_DEFAULT_STRATEGY) == Z_OK,
                         "deflateInit2");
        d.next_in = (Bytef*)text;
        d.avail_in = tlen;
        d.next_out = wire;
        d.avail_out = sizeof(wire);
        failed += expect(deflate(&d, Z_FINISH) == Z_STREAM_END, "deflate Z_FINISH");
        uInt clen = (uInt)(sizeof(wire) - d.avail_out);
        (void)deflateEnd(&d);

        failed += expect(inflateInit2(&i, windows[w]) == Z_OK, "inflateInit2");
        i.next_in = wire;
        i.avail_in = clen;
        i.next_out = plain;
        i.avail_out = sizeof(plain);
        failed += expect(inflate(&i, Z_FINISH) == Z_STREAM_END, "inflate Z_FINISH");
        uInt dlen = (uInt)(sizeof(plain) - i.avail_out);
        (void)inflateEnd(&i);
        failed += expect(dlen == tlen && memcmp(plain, text, tlen) == 0,
                         "raw/gzip round-trip");
    }

    failed += expect(zError(Z_DATA_ERROR) != NULL, "zError non-null");
    return failed;
}

int main(void) {
    int failed = 0;
    failed += test_versions_and_checksums();
    failed += test_oneshot_and_errors();
    failed += test_sync_flush_and_framing();
    if (failed != 0) {
        fprintf(stderr, "m4a-zlib-vectors: %d failures\n", failed);
        return 1;
    }
    printf("m4a-zlib-vectors: PASS\n");
    return 0;
}
