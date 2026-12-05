#pragma once

#define EXIT_INVALID_USAGE 2
#define LIBXKBCOMMON_VERSION "1.7.0"
#define LIBXKBCOMMON_TOOL_PATH "/usr/libexec/xkbcommon"
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#define DFLT_XKB_CONFIG_ROOT "/usr/share/X11/xkb"
#define DFLT_XKB_CONFIG_EXTRA_PATH "/etc/xkb"
#define XLOCALEDIR "/usr/share/X11/locale"

#define DEFAULT_XKB_RULES "evdev"
#define DEFAULT_XKB_MODEL "pc105"
#define DEFAULT_XKB_LAYOUT "us"
#define DEFAULT_XKB_VARIANT NULL
#define DEFAULT_XKB_OPTIONS NULL

#define HAVE_UNISTD_H 1
#define HAVE___BUILTIN_EXPECT 1
#undef HAVE_EACCESS
#undef HAVE_EUIDACCESS
#define HAVE_MMAP 1
#define HAVE_MKOSTEMP 1
#undef HAVE_POSIX_FALLOCATE
#define HAVE_STRNDUP 1
#define HAVE_ASPRINTF 1
#define HAVE_VASPRINTF 1
#undef HAVE_SECURE_GETENV
#undef HAVE___SECURE_GETENV

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
