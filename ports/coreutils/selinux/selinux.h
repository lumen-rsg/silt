#pragma once

#include <errno.h>

static inline void freecon(char* con) { (void)con; }
static inline int getfilecon(const char* path, char** con) {
    (void)path; (void)con; errno = ENOTSUP; return -1;
}
static inline int lgetfilecon(const char* path, char** con) {
    (void)path; (void)con; errno = ENOTSUP; return -1;
}
static inline int fgetfilecon(int fd, char** con) {
    (void)fd; (void)con; errno = ENOTSUP; return -1;
}
static inline int setfilecon(const char* path, const char* con) {
    (void)path; (void)con; errno = ENOTSUP; return -1;
}
static inline int lsetfilecon(const char* path, const char* con) {
    (void)path; (void)con; errno = ENOTSUP; return -1;
}
static inline int fsetfilecon(int fd, const char* con) {
    (void)fd; (void)con; errno = ENOTSUP; return -1;
}
static inline int getfscreatecon(char** con) {
    (void)con; errno = ENOTSUP; return -1;
}
static inline int matchpathcon(const char* path, unsigned int mode, char** con) {
    (void)path; (void)mode; (void)con; errno = ENOTSUP; return -1;
}
