#pragma once

#ifndef __TM_GMTOFF
#define __TM_GMTOFF tm_gmtoff
#endif
#ifndef __TM_ZONE
#define __TM_ZONE tm_zone
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <time.h>
#pragma GCC diagnostic pop
#if !defined(__NEWLIB__) && !defined(_GNU_SOURCE) && !defined(_BSD_SOURCE)
#ifndef tm_gmtoff
#define tm_gmtoff __tm_gmtoff
#endif
#ifndef tm_zone
#define tm_zone __tm_zone
#endif
#endif

#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif

extern char* tzname[2];
extern long timezone;
extern int daylight;

int clock_gettime(clockid_t clock_id, struct timespec* ts);
int nanosleep(const struct timespec* req, struct timespec* rem);
time_t time(time_t* tloc);
void tzset(void);
struct tm* gmtime(const time_t* timep);
struct tm* gmtime_r(const time_t* timep, struct tm* result);
struct tm* localtime(const time_t* timep);
struct tm* localtime_r(const time_t* timep, struct tm* result);
time_t mktime(struct tm* tm_ptr);
time_t timegm(struct tm* tm_ptr);
size_t strftime(char* s, size_t max, const char* format, const struct tm* tm_ptr);
