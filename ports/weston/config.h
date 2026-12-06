#ifndef SILT_WESTON_CONFIG_H
#define SILT_WESTON_CONFIG_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _ALL_SOURCE
#define _ALL_SOURCE 1
#endif

#define EGL_NO_X11 1
#define MESA_EGL_NO_X11_HEADERS 1
#define EGL_NO_PLATFORM_SPECIFIC_TYPES 1

#define PACKAGE_STRING "weston 14.0.0"
#define PACKAGE_VERSION "14.0.0"
#define VERSION "14.0.0"
#define PACKAGE_URL "https://wayland.freedesktop.org"
#define PACKAGE_BUGREPORT "https://gitlab.freedesktop.org/wayland/weston/issues/"

#define BINDIR "/bin"
#define DATADIR "/usr/share"
#define LIBEXECDIR "/lib"
#define MODULEDIR "/lib"
#define LIBWESTON_MODULEDIR "/lib"
#define WESTON_SHELL_CLIENT "weston-desktop-shell"
#define WESTON_DATA_DIR "/usr/share/weston"
#define WESTON_NATIVE_BACKEND "silt"

#define BUILD_HEADLESS_COMPOSITOR 1

#define MAJOR_IN_SYSMACROS 1
#define HAVE_MKOSTEMP 1
#define HAVE_STRCHRNUL 1
#define HAVE_INITGROUPS 1
#define HAVE_POSIX_FALLOCATE 1
#define HAVE_MEMFD_CREATE 1
#define HAVE_BUILTIN_CLZ 1
#define HAVE_BUILTIN_BSWAP32 1
#define HAVE_BUILTIN_POPCOUNT 1
#define HAVE_XKBCOMMON_COMPOSE 1

#endif
