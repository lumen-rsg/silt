#pragma once

#include <stddef.h>
#include <sys/types.h>

#ifndef GRND_NONBLOCK
#define GRND_NONBLOCK 0x0001U
#endif
#ifndef GRND_RANDOM
#define GRND_RANDOM 0x0002U
#endif

ssize_t getrandom(void* buffer, size_t length, unsigned int flags);
