#pragma once

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <sys/time.h>
#pragma GCC diagnostic pop

int gettimeofday(struct timeval* tv, void* tz);
