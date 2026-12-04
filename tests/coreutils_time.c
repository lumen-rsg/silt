#define _GNU_SOURCE 1
#include "../libc/time-helpers.h"

#include <assert.h>
#include <string.h>

static void test_epoch_and_leap(void) {
    struct tm tm;
    silt_decompose_time(0LL, 0L, "UTC", &tm);
    assert(tm.tm_year == 70 && tm.tm_mon == 0 && tm.tm_mday == 1);
    assert(tm.tm_hour == 0 && tm.tm_min == 0 && tm.tm_sec == 0);
    assert(tm.tm_wday == 4 && tm.tm_yday == 0);

    // 2024-02-29 23:59:59 UTC (leap day)
    struct tm leap = {
        .tm_year = 124, .tm_mon = 1, .tm_mday = 29,
        .tm_hour = 23, .tm_min = 59, .tm_sec = 59,
    };
    time_t t = silt_normalize_tm(&leap, 0L, "UTC");
    assert(t == 1709251199);
    assert(leap.tm_mon == 1 && leap.tm_mday == 29 && leap.tm_wday == 4);

    // Rollover 2024-02-28 + 1 day -> 2024-02-29
    leap.tm_mday = 28 + 1;
    leap.tm_hour = 0; leap.tm_min = 0; leap.tm_sec = 0;
    silt_normalize_tm(&leap, 0L, "UTC");
    assert(leap.tm_mon == 1 && leap.tm_mday == 29);

    // 1900 is not a leap year: 1900-02-28 + 1 day -> 1900-03-01
    struct tm y1900 = { .tm_year = 0, .tm_mon = 1, .tm_mday = 29 };
    silt_normalize_tm(&y1900, 0L, "UTC");
    assert(y1900.tm_year == 0 && y1900.tm_mon == 2 && y1900.tm_mday == 1);
}

static void test_tz_and_strftime(void) {
    SiltTzInfo tz;
    silt_parse_tz("UTC-3", &tz);
    assert(strcmp(tz.std_name, "UTC") == 0);
    assert(tz.utcoff == 3 * 3600);

    silt_parse_tz("EST+5:30", &tz);
    assert(strcmp(tz.std_name, "EST") == 0);
    assert(tz.utcoff == -(5 * 3600 + 30 * 60));

    struct tm tm;
    silt_decompose_time(1700000000LL, 0L, "UTC", &tm);
    char buf[128];
    size_t n = silt_strftime_impl(buf, sizeof(buf), "%F %T %Z %z", &tm);
    assert(n > 0);
    assert(strcmp(buf, "2023-11-14 22:13:20 UTC +0000") == 0);
}

int main(void) {
    test_epoch_and_leap();
    test_tz_and_strftime();
    return 0;
}
