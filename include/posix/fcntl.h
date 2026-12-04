#pragma once

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <fcntl.h>
#pragma GCC diagnostic pop

#ifndef AT_FDCWD
#define AT_FDCWD (-2)
#endif
#ifndef AT_EACCESS
#define AT_EACCESS 0x0001
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x0002
#endif
#ifndef AT_REMOVEDIR
#define AT_REMOVEDIR 0x0008
#endif

// Feature-test macros may hide the names, but must not change their ABI values.
#ifndef O_DIRECTORY
#define O_DIRECTORY _FDIRECTORY
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC _FNOINHERIT
#endif

#ifndef O_NOFOLLOW
#define O_NOFOLLOW _FNOFOLLOW
#endif

#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC 14
#endif

int openat(int directory, const char* path, int flags, ...);
int faccessat(int directory, const char* path, int mode, int flags);
