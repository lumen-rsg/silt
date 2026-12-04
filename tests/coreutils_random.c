#include "../libc/random-helpers.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_splitmix_and_fill(void) {
    uint8_t a[37] = {0};
    uint8_t b[37] = {0};
    silt_fill_whitened_bytes(a, sizeof(a), 1ULL);
    silt_fill_whitened_bytes(b, sizeof(b), 2ULL);
    assert(memcmp(a, b, sizeof(a)) != 0);

    int nonzero = 0;
    for (size_t i = 0; i < sizeof(a); i++) {
        if (a[i] != 0) nonzero++;
    }
    assert(nonzero > 16);
}

static void test_template_validation_and_base62(void) {
    errno = 0;
    assert(silt_validate_mktemp_template(NULL) == NULL);
    assert(errno == EINVAL);

    char too_short[] = "XXXXX";
    errno = 0;
    assert(silt_validate_mktemp_template(too_short) == NULL);
    assert(errno == EINVAL);

    char bad_suffix[] = "tmp.XXXXXY";
    errno = 0;
    assert(silt_validate_mktemp_template(bad_suffix) == NULL);
    assert(errno == EINVAL);

    char good[] = "/tmp/silt.XXXXXX";
    char* suf = silt_validate_mktemp_template(good);
    assert(suf == good + 10);

    uint8_t sample[6] = {0, 25, 26, 51, 52, 61};
    silt_fill_base62_suffix(suf, sample);
    assert(strcmp(suf, "azAZ09") == 0);
}

int main(void) {
    test_splitmix_and_fill();
    test_template_validation_and_base62();
    return 0;
}
