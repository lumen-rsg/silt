#include <errno.h>
#include <string.h>

#include "../libc/strtod-impl.h"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)
static double abs_val(double v) { return v < 0 ? -v : v; }

int main(void) {
    char* end = NULL;

    CHECK(silt_strtod_impl("0", &end) == 0.0 && *end == '\0');
    CHECK(silt_strtod_impl("  -12.5s", &end) == -12.5 && *end == 's');
    CHECK(abs_val(silt_strtod_impl(".05", &end) - 0.05) < 1e-12 && *end == '\0');
    CHECK(abs_val(silt_strtod_impl("1e-2", &end) - 0.01) < 1e-12 && *end == '\0');
    CHECK(silt_strtod_impl("1.5E+3", &end) == 1500.0 && *end == '\0');
    CHECK(silt_strtod_impl("2e", &end) == 2.0 && *end == 'e');

    double inf_v = silt_strtod_impl("inf", &end);
    CHECK(__builtin_isinf(inf_v) && inf_v > 0 && *end == '\0');
    double ninf_v = silt_strtod_impl("-INFINITY", &end);
    CHECK(__builtin_isinf(ninf_v) && ninf_v < 0 && *end == '\0');
    double nan_v = silt_strtod_impl("NaN", &end);
    CHECK(__builtin_isnan(nan_v) && *end == '\0');

    errno = 0;
    double ovf = silt_strtod_impl("1e500", &end);
    CHECK(__builtin_isinf(ovf) && errno == ERANGE);

    errno = 0;
    double udf = silt_strtod_impl("1e-500", &end);
    CHECK(udf == 0.0 && errno == ERANGE);

    const char* bad = "xyz";
    CHECK(silt_strtod_impl(bad, &end) == 0.0 && end == bad);
    return 0;
}
