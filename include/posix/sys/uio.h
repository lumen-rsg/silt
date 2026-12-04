#pragma once

#include <stddef.h>
#include <sys/types.h>

struct iovec {
    void* iov_base;
    size_t iov_len;
};
