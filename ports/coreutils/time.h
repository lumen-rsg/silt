#pragma once

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <time.h>
#pragma GCC diagnostic pop

#ifndef _GL_TIME_RZ_T
#define _GL_TIME_RZ_T 1
typedef struct tm_zone* timezone_t;
timezone_t tzalloc(const char* name);
void tzfree(timezone_t tz);
struct tm* localtime_rz(timezone_t tz, const time_t* timer, struct tm* result);
time_t mktime_z(timezone_t tz, struct tm* tm_ptr);
#endif
