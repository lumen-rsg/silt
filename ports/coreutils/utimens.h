#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

static inline int fdutimensat(int fd, int dir, const char* file,
                              const struct timespec ts[2], int atflag) {
    if (file) return utimensat(dir, file, ts, atflag);
    return futimens(fd, ts);
}
