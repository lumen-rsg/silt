#pragma once

#include <time.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <sys/stat.h>
#pragma GCC diagnostic pop

#ifndef UTIME_NOW
#define UTIME_NOW ((1L << 30) - 1L)
#endif
#ifndef UTIME_OMIT
#define UTIME_OMIT ((1L << 30) - 2L)
#endif

int lstat(const char* path, struct stat* status);
mode_t umask(mode_t mask);
int fstatat(int directory, const char* path, struct stat* status, int flags);
int mkdirat(int directory, const char* path, mode_t mode);
int utimensat(int directory, const char* path, const struct timespec times[2], int flags);
int futimens(int descriptor, const struct timespec times[2]);
int chmod(const char* path, mode_t mode);
int fchmod(int descriptor, mode_t mode);
int fchmodat(int directory, const char* path, mode_t mode, int flags);
int mkfifo(const char* path, mode_t mode);
int mkfifoat(int directory, const char* path, mode_t mode);
int mknod(const char* path, mode_t mode, dev_t dev);
int mknodat(int directory, const char* path, mode_t mode, dev_t dev);
