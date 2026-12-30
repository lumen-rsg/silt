#pragma once

#if !defined(__NEWLIB__) && !defined(__GLIBC__)
#include <signal.h>
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <sys/select.h>
#pragma GCC diagnostic pop
