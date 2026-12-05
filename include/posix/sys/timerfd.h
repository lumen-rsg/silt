#pragma once

#include <sys/timespec.h>
#include <time.h>

#define TFD_CLOEXEC       0x80000
#define TFD_NONBLOCK      0x00800
#define TFD_TIMER_ABSTIME 0x00001

int timerfd_create(int clockid, int flags);
int timerfd_settime(int fd, int flags, const struct itimerspec* new_value,
                    struct itimerspec* old_value);
int timerfd_gettime(int fd, struct itimerspec* curr_value);
