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
    return 0;
}
