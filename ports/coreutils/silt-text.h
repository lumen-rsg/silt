#pragma once
#define SILT_NO_STUB_CTYPE 1
#include "silt-inspection.h"
#undef c_isdigit
#undef gettext
#undef ARGMATCH_VERIFY
#undef XARGMATCH
#undef affirm
#undef FADVISE_SEQUENTIAL
#include "c-ctype.h"
#include "assure.h"
#include "argmatch.h"
#undef XARGMATCH
#define XARGMATCH(option, arg, strings, values) ((values)[silt_argmatch(option, arg, strings)])
#undef bindtextdomain
#undef textdomain
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

#ifndef SIGTRAP
#define SIGTRAP 5
#endif

enum quoting_style {
    c_maybe_quoting_style = 0,
    shell_escape_quoting_style = 1,
    locale_quoting_style = 2,
};

static inline const char* quotearg_n_style_colon(int n, enum quoting_style style, const char* arg) {
    (void)n;
    (void)style;
    return quote(arg);
}

static inline const char* quotearg_n_style(int n, enum quoting_style style, const char* arg) {
    (void)n;
    (void)style;
    return quote(arg);
}

static inline const char* quotearg_style(enum quoting_style style, const char* arg) {
    (void)style;
    return quote(arg);
}

void usage(int status) __attribute__((noreturn));

#ifndef EXIT_CANCELED
#define EXIT_CANCELED 125
#endif
#ifndef EXIT_CANNOT_INVOKE
#define EXIT_CANNOT_INVOKE 126
#endif
#ifndef EXIT_ENOENT
#define EXIT_ENOENT 127
#endif

#ifndef MODE_RW_UGO
#define MODE_RW_UGO (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH)
#endif
#ifndef S_IRWXUGO
#define S_IRWXUGO (S_IRWXU | S_IRWXG | S_IRWXO)
#endif

#ifndef GETOPT_SELINUX_CONTEXT_OPTION_DECL
#define GETOPT_SELINUX_CONTEXT_OPTION_DECL "context", optional_argument, NULL, 'Z'
#endif
#ifndef close_stdin
#define close_stdin close_stdout
#endif

static inline int is_selinux_enabled(void) { return 0; }
static inline int setfscreatecon(const char* context) {
    (void)context; errno = ENOTSUP; return -1;
}

#include <dirent.h>
static inline bool dot_or_dotdot(const char* file_name) {
    return file_name[0] == '.' && (file_name[1] == '\0' || (file_name[1] == '.' && file_name[2] == '\0'));
}
static inline void emit_cycle_warning(const char* file_name) {
    error(0, 0, "WARNING: Circular directory structure.\nThis almost certainly means that you have a corrupted file system.\nNOTIFY YOUR SYSTEM MANAGER.\nThe following directory is part of the cycle:\n  %s\n", quote(file_name));
}
enum {
    DS_UNKNOWN = -2,
    DS_EMPTY = -1,
    DS_NONEMPTY = 0,
};
static inline int directory_status(int fd_cwd, const char* dir) {
    int fd = openat(fd_cwd, dir, O_RDONLY | O_DIRECTORY | O_NOCTTY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    DIR* dirp = fdopendir(fd);
    if (!dirp) {
        int saved = errno;
        close(fd);
        return saved;
    }
    errno = 0;
    bool no_entries = !readdir_ignoring_dot_and_dotdot(dirp);
    int saved = errno;
    closedir(dirp);
    return no_entries && saved == 0 ? DS_EMPTY : saved;
}

#ifndef SIGNUM_BOUND
#define SIGNUM_BOUND (NSIG - 1)
#endif
#ifndef SIG2STR_MAX
#define SIG2STR_MAX 32
#endif
int sig2str(int signum, char* signame);
int str2sig(const char* signame, int* signum);

#define C_ISSPACE_CHARS " \t\n\v\f\r"
#define devmsg(...) do { if (dev_debug) fprintf(stderr, __VA_ARGS__); } while (0)
static inline void oputs_(const char* program, const char* option) {
    (void)program;
    fputs(option, stdout);
}

static inline void emit_exec_status(const char* program) {
    printf("\nExit status:\n"
           "  125  if the %s command itself fails\n"
           "  126  if COMMAND is found but cannot be invoked\n"
           "  127  if COMMAND cannot be found\n", program);
}

#define STREQ_LEN(a, b, n) (strncmp((a), (b), (n)) == 0)
#define STRPREFIX(a, b) (strncmp((a), (b), strlen(b)) == 0)

#ifndef ARRAY_CARDINALITY
#define ARRAY_CARDINALITY(array) (sizeof(array) / sizeof(*(array)))
#endif
#ifndef countof
#define countof(array) ARRAY_CARDINALITY(array)
#endif

#ifndef ATTRIBUTE_NORETURN
#define ATTRIBUTE_NORETURN __attribute__((noreturn))
#endif
#ifndef ATTRIBUTE_MALLOC
#define ATTRIBUTE_MALLOC __attribute__((malloc))
#endif
#ifndef ATTRIBUTE_COLD
#define ATTRIBUTE_COLD
#endif
#ifndef ATTRIBUTE_CONST
#define ATTRIBUTE_CONST _GL_ATTRIBUTE_CONST
#endif
#ifndef mbszero
#define mbszero(ps) memset((ps), 0, sizeof(*(ps)))
#endif
#ifndef timetostr
#define timetostr(t, buf) imaxtostr((intmax_t)(t), (buf))
#endif
#include "timespec.h"
#ifndef ATTRIBUTE_NONNULL
#define ATTRIBUTE_NONNULL(args) __attribute__((nonnull args))
#endif
#ifndef ATTRIBUTE_NONSTRING
#define ATTRIBUTE_NONSTRING _GL_ATTRIBUTE_NONSTRING
#endif
#define DECIMAL_DIGIT_ACCUMULATE(Accum, Digit_val) \
    (!ckd_mul(&(Accum), (Accum), 10) && !ckd_add(&(Accum), (Accum), (Digit_val)))
static inline unsigned long int select_plural(uintmax_t n) {
    return n <= ULONG_MAX ? (unsigned long int)n : (unsigned long int)(n % 1000000UL + 1000000UL);
}

#define ISSPACE(c) isspace(to_uchar(c))
#define ISBLANK(c) isblank(to_uchar(c))
#define ISDIGIT(c) isdigit(to_uchar(c))
#define ISPRINT(c) isprint(to_uchar(c))
#define ISXDIGIT(c) isxdigit(to_uchar(c))
#define ISUPPER(c) isupper(to_uchar(c))
#define ISLOWER(c) islower(to_uchar(c))
#define ISALPHA(c) isalpha(to_uchar(c))
#define ISALNUM(c) isalnum(to_uchar(c))
#define ISCNTRL(c) iscntrl(to_uchar(c))
#define ISGRAPH(c) isgraph(to_uchar(c))
#define ISPUNCT(c) ispunct(to_uchar(c))

static inline bool is_utf8_charset(void) { return false; }

static inline FILE* fopen_safer(const char* path, const char* mode) {
    return fopen(path, mode);
}

static inline FILE* freopen_safer(const char* path, const char* mode, FILE* stream) {
    return freopen(path, mode, stream);
}

int close_stream(FILE* stream);

static inline void* ptr_align(const void* ptr, size_t alignment) {
    uintptr_t p0 = (uintptr_t)ptr;
    uintptr_t p1 = p0 + alignment - 1U;
    return (void*)(p1 - (p1 % alignment));
}

char* xstrdup(const char* string);
void* xmemdup(const void* source, size_t size);
void* x2nrealloc(void* pointer, size_t* capacity, size_t element_size);
char* xcharalloc(size_t count);
void* xcalloc(size_t count, size_t size);
void* xreallocarray(void* pointer, size_t count, size_t size);
void* xzalloc(size_t size);
void* xirealloc(void* pointer, idx_t size);
void* xireallocarray(void* pointer, idx_t count, idx_t size);
