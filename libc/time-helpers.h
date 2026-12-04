#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    char std_name[16];
    long utcoff; // Seconds east of UTC (matches tm_gmtoff).
} SiltTzInfo;

static inline int64_t silt_floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    int64_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) q--;
    return q;
}

// Howard Hinnant's civil-from-days / days-from-civil algorithms (public domain).
static inline int64_t silt_days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2U;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153U * (m + (m > 2U ? (unsigned)-3 : 9U)) + 2U) / 5U + d - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097LL + (int64_t)doe - 719468LL;
}

static inline void silt_civil_from_days(int64_t z, int64_t* out_y, unsigned* out_m, unsigned* out_d) {
    z += 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    unsigned doe = (unsigned)(z - era * 146097LL);
    unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = (int64_t)yoe + era * 400LL;
    unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    unsigned mp = (5U * doy + 2U) / 153U;
    unsigned d = doy - (153U * mp + 2U) / 5U + 1U;
    unsigned m = mp + (mp < 10U ? 3U : (unsigned)-9);
    y += (m <= 2U);
    *out_y = y;
    *out_m = m;
    *out_d = d;
}

static inline int silt_is_leap_year(int64_t y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static inline void silt_parse_tz(const char* tz_env, SiltTzInfo* out) {
    memcpy(out->std_name, "UTC", 4);
    out->utcoff = 0;
    if (!tz_env || !*tz_env) return;
    if (tz_env[0] == ':') tz_env++;
    if (!*tz_env) return;

    size_t nlen = 0;
    while (tz_env[nlen] && !((tz_env[nlen] >= '0' && tz_env[nlen] <= '9')
                             || tz_env[nlen] == '+' || tz_env[nlen] == '-' || tz_env[nlen] == ',')) {
        if (nlen + 1U < sizeof(out->std_name)) out->std_name[nlen] = tz_env[nlen];
        nlen++;
    }
    if (nlen == 0) return;
    size_t copy_len = nlen < sizeof(out->std_name) - 1U ? nlen : sizeof(out->std_name) - 1U;
    out->std_name[copy_len] = '\0';

    const char* p = tz_env + nlen;
    if (!*p || *p == ',') return;
    int posix_sign = 1; // POSIX TZ sign: positive means west of UTC (negative tm_gmtoff).
    if (*p == '+') { posix_sign = 1; p++; }
    else if (*p == '-') { posix_sign = -1; p++; }

    long hh = 0, mm = 0, ss = 0;
    if (*p < '0' || *p > '9') return;
    while (*p >= '0' && *p <= '9') { hh = hh * 10 + (*p++ - '0'); }
    if (*p == ':') {
        p++;
        while (*p >= '0' && *p <= '9') { mm = mm * 10 + (*p++ - '0'); }
        if (*p == ':') {
            p++;
            while (*p >= '0' && *p <= '9') { ss = ss * 10 + (*p++ - '0'); }
        }
    }
    long west_sec = posix_sign * (hh * 3600L + mm * 60L + ss);
    out->utcoff = -west_sec;
}

static inline struct tm* silt_decompose_time(int64_t unix_sec, long utcoff,
                                             const char* zone_name, struct tm* out) {
    static const unsigned yday_cum[12] = {
        0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
    };
    int64_t local_sec = unix_sec + (int64_t)utcoff;
    int64_t days = silt_floor_div(local_sec, 86400LL);
    int64_t rem = local_sec - days * 86400LL;

    int64_t y = 0;
    unsigned m = 0, d = 0;
    silt_civil_from_days(days, &y, &m, &d);

    out->tm_sec = (int)(rem % 60LL);
    out->tm_min = (int)((rem / 60LL) % 60LL);
    out->tm_hour = (int)(rem / 3600LL);
    out->tm_mday = (int)d;
    out->tm_mon = (int)(m - 1U);
    out->tm_year = (int)(y - 1900LL);
    int wday = (int)((days + 4LL) % 7LL);
    if (wday < 0) wday += 7;
    out->tm_wday = wday;
    out->tm_yday = (int)(yday_cum[m - 1U] + (d - 1U) + ((m > 2U && silt_is_leap_year(y)) ? 1U : 0U));
    out->tm_isdst = 0;
    out->tm_gmtoff = utcoff;
    out->tm_zone = zone_name;
    return out;
}

static inline time_t silt_normalize_tm(struct tm* tm_ptr, long utcoff, const char* zone_name) {
    int64_t year = (int64_t)tm_ptr->tm_year + 1900LL;
    int64_t mon = (int64_t)tm_ptr->tm_mon;
    int64_t y_adj = silt_floor_div(mon, 12LL);
    year += y_adj;
    mon -= y_adj * 12LL;

    int64_t days = silt_days_from_civil(year, (unsigned)(mon + 1LL), 1U)
                 + (int64_t)tm_ptr->tm_mday - 1LL;
    int64_t total_sec = days * 86400LL
                      + (int64_t)tm_ptr->tm_hour * 3600LL
                      + (int64_t)tm_ptr->tm_min * 60LL
                      + (int64_t)tm_ptr->tm_sec
                      - (int64_t)utcoff;
    silt_decompose_time(total_sec, utcoff, zone_name, tm_ptr);
    return (time_t)total_sec;
}

static inline size_t silt_strftime_impl(char* s, size_t max, const char* format,
                                        const struct tm* tm_ptr) {
    static const char* const wday_abbr[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char* const wday_full[7] = {
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
    };
    static const char* const mon_abbr[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    static const char* const mon_full[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    if (!s || !format || !tm_ptr || max == 0) return 0;

    size_t pos = 0;
    while (*format) {
        if (*format != '%') {
            if (pos + 1U >= max) return 0;
            s[pos++] = *format++;
            continue;
        }
        format++;
        if (*format == 'E' || *format == 'O') format++;
        char spec = *format++;
        if (!spec) break;

        char tmp[64];
        const char* add = tmp;
        size_t len = 0;
        int wday = (tm_ptr->tm_wday >= 0 && tm_ptr->tm_wday < 7) ? tm_ptr->tm_wday : 0;
        int mon = (tm_ptr->tm_mon >= 0 && tm_ptr->tm_mon < 12) ? tm_ptr->tm_mon : 0;
        int year = tm_ptr->tm_year + 1900;

        switch (spec) {
            case '%': tmp[0] = '%'; len = 1; break;
            case 'n': tmp[0] = '\n'; len = 1; break;
            case 't': tmp[0] = '\t'; len = 1; break;
            case 'a': add = wday_abbr[wday]; len = strlen(add); break;
            case 'A': add = wday_full[wday]; len = strlen(add); break;
            case 'b':
            case 'h': add = mon_abbr[mon]; len = strlen(add); break;
            case 'B': add = mon_full[mon]; len = strlen(add); break;
            case 'Y': len = (size_t)snprintf(tmp, sizeof(tmp), "%04d", year); break;
            case 'y': {
                int y2 = year % 100;
                if (y2 < 0) y2 += 100;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", y2);
                break;
            }
            case 'C': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", year / 100); break;
            case 'm': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", tm_ptr->tm_mon + 1); break;
            case 'd': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", tm_ptr->tm_mday); break;
            case 'e': len = (size_t)snprintf(tmp, sizeof(tmp), "%2d", tm_ptr->tm_mday); break;
            case 'H': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", tm_ptr->tm_hour); break;
            case 'k': len = (size_t)snprintf(tmp, sizeof(tmp), "%2d", tm_ptr->tm_hour); break;
            case 'I': {
                int h12 = tm_ptr->tm_hour % 12;
                if (h12 == 0) h12 = 12;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", h12);
                break;
            }
            case 'l': {
                int h12 = tm_ptr->tm_hour % 12;
                if (h12 == 0) h12 = 12;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%2d", h12);
                break;
            }
            case 'M': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", tm_ptr->tm_min); break;
            case 'S': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d", tm_ptr->tm_sec); break;
            case 'p': add = tm_ptr->tm_hour < 12 ? "AM" : "PM"; len = 2; break;
            case 'P': add = tm_ptr->tm_hour < 12 ? "am" : "pm"; len = 2; break;
            case 'u': len = (size_t)snprintf(tmp, sizeof(tmp), "%d", wday == 0 ? 7 : wday); break;
            case 'w': len = (size_t)snprintf(tmp, sizeof(tmp), "%d", wday); break;
            case 'j': len = (size_t)snprintf(tmp, sizeof(tmp), "%03d", tm_ptr->tm_yday + 1); break;
            case 'F': len = (size_t)snprintf(tmp, sizeof(tmp), "%04d-%02d-%02d",
                                             year, tm_ptr->tm_mon + 1, tm_ptr->tm_mday); break;
            case 'T': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d",
                                             tm_ptr->tm_hour, tm_ptr->tm_min, tm_ptr->tm_sec); break;
            case 'R': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d:%02d",
                                             tm_ptr->tm_hour, tm_ptr->tm_min); break;
            case 'D':
            case 'x': {
                int y2 = year % 100;
                if (y2 < 0) y2 += 100;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%02d/%02d/%02d",
                                             tm_ptr->tm_mon + 1, tm_ptr->tm_mday, y2);
                break;
            }
            case 'X': len = (size_t)snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d",
                                             tm_ptr->tm_hour, tm_ptr->tm_min, tm_ptr->tm_sec); break;
            case 'r': {
                int h12 = tm_ptr->tm_hour % 12;
                if (h12 == 0) h12 = 12;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%02d:%02d:%02d %s",
                                             h12, tm_ptr->tm_min, tm_ptr->tm_sec,
                                             tm_ptr->tm_hour < 12 ? "AM" : "PM");
                break;
            }
            case 'c': len = (size_t)snprintf(tmp, sizeof(tmp), "%s %s %2d %02d:%02d:%02d %04d",
                                             wday_abbr[wday], mon_abbr[mon], tm_ptr->tm_mday,
                                             tm_ptr->tm_hour, tm_ptr->tm_min, tm_ptr->tm_sec, year); break;
            case 's': {
                struct tm copy = *tm_ptr;
                int64_t secs = silt_days_from_civil((int64_t)copy.tm_year + 1900LL,
                                                    (unsigned)(copy.tm_mon + 1),
                                                    (unsigned)copy.tm_mday) * 86400LL
                             + (int64_t)copy.tm_hour * 3600LL
                             + (int64_t)copy.tm_min * 60LL
                             + (int64_t)copy.tm_sec
                             - (int64_t)copy.tm_gmtoff;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%lld", (long long)secs);
                break;
            }
            case 'z': {
                long off = tm_ptr->tm_gmtoff;
                char sign = off < 0 ? '-' : '+';
                long aoff = off < 0 ? -off : off;
                len = (size_t)snprintf(tmp, sizeof(tmp), "%c%02ld%02ld",
                                             sign, aoff / 3600L, (aoff / 60L) % 60L);
                break;
            }
            case 'Z':
                add = tm_ptr->tm_zone ? tm_ptr->tm_zone : "UTC";
                len = strlen(add);
                break;
            default:
                tmp[0] = '%';
                tmp[1] = spec;
                len = 2;
                break;
        }
        if (pos + len >= max) return 0;
        memcpy(s + pos, add, len);
        pos += len;
    }
    s[pos] = '\0';
    return pos;
}
