#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define vsnprintf silt_vsnprintf
#define snprintf silt_snprintf
#include "../libc/format.c"
#undef vsnprintf
#undef snprintf

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

int main(void) {
    char buf[128];

    CHECK(silt_snprintf(buf, sizeof(buf), "%02x%02X", 5, 255) == 4);
    CHECK(strcmp(buf, "05FF") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%7ju", (uintmax_t)42) == 7);
    CHECK(strcmp(buf, "     42") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%-10s (%2d)", "SIGINT", 2) == 15);
    CHECK(strcmp(buf, "SIGINT     ( 2)") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%#x %#X %#o %#o", 0x1a, 0x1a, 8, 0) == 15);
    CHECK(strcmp(buf, "0x1a 0X1A 010 0") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%+d % d %05d %.4d %.0d", 7, 7, -42, -42, 0) == 18);
    CHECK(strcmp(buf, "+7  7 -0042 -0042 ") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%#06x", 0x1a) == 6);
    CHECK(strcmp(buf, "0x001a") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%*.*s", 6, 3, "abcdef") == 6);
    CHECK(strcmp(buf, "   abc") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%*s", -5, "hi") == 5);
    CHECK(strcmp(buf, "hi   ") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%hhu %hd %ld %lld %zu %td",
                        (unsigned char)250, (short)-3, -100000L, 10000000000LL,
                        (size_t)99, (ptrdiff_t)-12) == 33);
    CHECK(strcmp(buf, "250 -3 -100000 10000000000 99 -12") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%3c %-3c", 'a', 'b') == 7);
    CHECK(strcmp(buf, "  a b  ") == 0);

    CHECK(silt_snprintf(NULL, 0, "hello %d", 123) == 9);
    CHECK(silt_snprintf(buf, 5, "hello %d", 123) == 9);
    CHECK(strcmp(buf, "hell") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%.2f %.0f %+.2f", 3.14159, 9.9, -0.0) == 13);
    CHECK(strcmp(buf, "3.14 10 -0.00") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%e %E", 1234.5, 0.0125) == 25);
    CHECK(strcmp(buf, "1.234500e+03 1.250000E-02") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%g %g %#g %G", 0.0001, 0.00001, 2.0, 1234567.0) == 32);
    CHECK(strcmp(buf, "0.0001 1e-05 2.00000 1.23457E+06") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%a %A", 1.5, 0.0) == 15);
    CHECK(strcmp(buf, "0x1.8p+0 0X0P+0") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%Lf %6.1f", 2.5L, 1.0 / 0.0) == 15);
    CHECK(strcmp(buf, "2.500000    inf") == 0);

    CHECK(silt_snprintf(buf, sizeof(buf), "%F %06.1f", __builtin_nan(""), 3.5) == 10);
    CHECK(strcmp(buf, "NAN 0003.5") == 0);
    return 0;
}
