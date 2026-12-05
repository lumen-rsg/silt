#pragma once

#include <stdint.h>

typedef uint64_t eventfd_t;

#define EFD_SEMAPHORE 0x00001
#define EFD_CLOEXEC   0x80000
#define EFD_NONBLOCK  0x00800

int eventfd(unsigned int initval, int flags);
int eventfd_read(int fd, eventfd_t* value);
int eventfd_write(int fd, eventfd_t value);
