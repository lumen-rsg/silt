#pragma once
#define _GNU_SOURCE 1

// Audited C1 configuration, not host configure output. Only the selected
// command and support sources consume this file. Silt has C-locale paths.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define _GL_CONFIG_H_INCLUDED 1
#define GNULIB_DIRNAME 1
#define GNULIB_FILENAMECAT 1
#define GNULIB_AREADLINKAT 1
#define GNULIB_AREADLINKAT_WITH_SIZE 1
#define GNULIB_XALLOC 1
#define GNULIB_XALLOC_DIE 1
#define DOUBLE_SLASH_IS_DISTINCT_ROOT 0
#define _GL_ATTRIBUTE_MALLOC __attribute__((malloc))
#define _GL_ATTRIBUTE_DEALLOC_FREE
#define _GL_ATTRIBUTE_DEALLOC(f, i)
#define _GL_ATTRIBUTE_PURE __attribute__((pure))
#define _GL_ATTRIBUTE_RETURNS_NONNULL __attribute__((returns_nonnull))
#define _GL_ATTRIBUTE_ALLOC_SIZE(args) __attribute__((alloc_size args))
#define _GL_INLINE_HEADER_BEGIN
#define _GL_INLINE_HEADER_END
#define _GL_INLINE static inline
#define _GL_EXTERN_INLINE extern inline
#define _GL_ATTRIBUTE_NONSTRING __attribute__((__nonstring__))
#define _GL_ATTRIBUTE_CONST __attribute__((__const__))
#define __getopt_argv_const const
#define GNULIB_TEXT_DOMAIN "coreutils"
#define PACKAGE "coreutils"
#define PACKAGE_NAME "GNU coreutils"
#define PACKAGE_BUGREPORT "bug-coreutils@gnu.org"
#define LOCALEDIR "/usr/share/locale"
#define _GL_UNUSED __attribute__((unused))

#define HAVE_COPY_FILE_RANGE 0
#define HAVE_SPLICE 0
#define HAVE_STROPTS_H 0
#ifndef MAYBE_UNUSED
#define MAYBE_UNUSED _GL_ATTRIBUTE_MAYBE_UNUSED
#endif

#define _GL_ATTRIBUTE_NONNULL(args) __attribute__((nonnull args))
#define _GL_ARG_NONNULL(args) __attribute__((nonnull args))

#define SILT_FINITE_TAIL 1
#define SILT_C_LOCALE 1
#define HAVE_INOTIFY 0
#define HAVE_FIFO_PIPES 1

#ifndef S_TYPEISSHM
#define S_TYPEISSHM(s) 0
#endif
#ifndef S_TYPEISTMO
#define S_TYPEISTMO(s) 0
#endif
#ifndef S_TYPEISSEM
#define S_TYPEISSEM(s) 0
#endif
#ifndef S_TYPEISMQ
#define S_TYPEISMQ(s) 0
#endif
#ifndef S_ISWHT
#define S_ISWHT(m) 0
#endif
#ifndef S_ISCTG
#define S_ISCTG(m) 0
#endif
#ifndef S_ISDOOR
#define S_ISDOOR(m) 0
#endif
#ifndef S_ISMPB
#define S_ISMPB(m) 0
#endif
#ifndef S_ISMPC
#define S_ISMPC(m) 0
#endif
#ifndef S_ISMPX
#define S_ISMPX(m) 0
#endif
#ifndef S_ISNWK
#define S_ISNWK(m) 0
#endif
#ifndef S_ISPORT
#define S_ISPORT(m) 0
#endif
#ifndef SSIZE_MAX
#define SSIZE_MAX INT64_MAX
#endif
#ifndef ULLONG_WIDTH
#define ULLONG_WIDTH (sizeof(unsigned long long) * 8)
#endif
#ifndef __always_inline
#define __always_inline inline __attribute__((__always_inline__))
#endif
void* rawmemchr(const void* buffer, int byte);

#define _GL_ATTRIBUTE_SENTINEL(args) __attribute__((sentinel args))

#define HAVE_PAUSE 0
#define HAVE_CLOCK_GETTIME 1
#define HAVE_STRUCT_TM_TM_ZONE 1
#define HAVE_TM_GMTOFF 1
#define HAVE_TZSET 1
#define HAVE_LOCALTIME_R 1
#define HAVE_GMTIME_R 1
#define HAVE_MKTIME 1
#define HAVE_TIMEGM 1
#define HAVE_STRTOLD 1
#define GNULIB_PARSE_DATETIME2 1
#define HAVE_OPENAT 1
#define HAVE_FSTATAT 1
#define HAVE_FDOPENDIR 1
#define HAVE_DIRFD 1
#define HAVE_FCHDIR 1
#define HAVE_UNLINKAT 1
#define HAVE_STRUCT_DIRENT_D_TYPE 1
#define HAVE_WORKING_O_NOFOLLOW 1
#define HAVE_LCHOWN 0
#define HAVE_FCHMOD 1
#define HAVE_READLINKAT 1
#define HAVE_RENAMEAT 1
#define HAVE_SYS_IOCTL_H 1
#define GWINSZ_IN_SYS_IOCTL 1
#define HAVE_TERMIOS_H 1
#define STAT_STATVFS 1
#define HAVE_STRUCT_STATVFS_F_BASETYPE 0
#define HAVE_STRUCT_STATVFS_F_FSTYPENAME 0
#define HAVE_STRUCT_STATVFS_F_TYPE 1
#define HAVE_STRUCT_STATVFS_F_NAMEMAX 1
#define _GL_ATTRIBUTE_DEPRECATED
#define PROMOTED_MODE_T int
#define S_IRWXUGO 0777
#define HAVE_SYNCFS 0
#define USE_SELINUX 0
#define HAVE_OPENSSL_MD5 0
#define USE_LINUX_CRYPTO_API 0
#define HAVE_OPENSSL_SHA256 0
#define HAVE_OPENSSL_SHA512 0
#define HAVE_MALLOC_POSIX 1
#define HAVE_STRTOIMAX 1
#define HAVE_LONG_LONG_INT 1
#define HAVE_UNSIGNED_LONG_LONG_INT 1
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define _GL_ATTRIBUTE_COLD
#define _GL_ATTRIBUTE_FORMAT(spec)
#define _GL_ATTRIBUTE_FALLTHROUGH __attribute__((fallthrough))
#define _GL_ATTRIBUTE_NODISCARD
#define _GL_ATTRIBUTE_MAYBE_UNUSED __attribute__((unused))
#define _GL_CMP(n1, n2) (((n1) > (n2)) - ((n1) < (n2)))
#ifdef __GNUC__
#define _GL_GNUC_PREREQ(major, minor) ((major) < __GNUC__ + ((minor) <= __GNUC_MINOR__))
#else
#define _GL_GNUC_PREREQ(major, minor) 0
#endif
#ifndef FLEXIBLE_ARRAY_MEMBER
#define FLEXIBLE_ARRAY_MEMBER
#endif
#ifndef off64_t
typedef int64_t off64_t;
#endif
#ifndef memeq
#define memeq(a, b, n) (memcmp((a), (b), (n)) == 0)
#endif
#ifndef streq
#define streq(a, b) (strcmp((a), (b)) == 0)
#endif
#ifndef strnul
#define strnul(s) ((char*)(s) + strlen(s))
#endif
#ifndef mbszero
#define mbszero(ps) memset((ps), 0, sizeof(*(ps)))
#endif
#ifndef vzprintf
#define vzprintf vprintf
#endif
#ifndef vfzprintf
#define vfzprintf vfprintf
#endif
#ifndef vaszprintf
#define vaszprintf vasprintf
#endif
