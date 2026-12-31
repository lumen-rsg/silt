#include "silt-text.h"

SiltCoreutilsIoBuf silt_coreutils_iobuf;

void* xcalloc(size_t count, size_t size) {
    size_t total;
    if (ckd_mul(&total, count, size)) xalloc_die();
    void* ptr = calloc(count ? count : 1U, size ? size : 1U);
    if (!ptr) xalloc_die();
    return ptr;
}

void* xzalloc(size_t size) {
    return xcalloc(1U, size);
}

void* xreallocarray(void* pointer, size_t count, size_t size) {
    size_t total;
    if (ckd_mul(&total, count, size)) xalloc_die();
    return xrealloc(pointer, total);
}

void* xirealloc(void* pointer, idx_t size) {
    if (size < 0) xalloc_die();
    return xrealloc(pointer, (size_t)size);
}

void* xireallocarray(void* pointer, idx_t count, idx_t size) {
    if (count < 0 || size < 0) xalloc_die();
    return xreallocarray(pointer, (size_t)count, (size_t)size);
}

void* x2nrealloc(void* pointer, size_t* capacity, size_t element_size) {
    size_t n = *capacity;
    if (!pointer) {
        if (!n) {
            enum { DEFAULT_MXFAST = 64 * sizeof(size_t) / 4 };
            n = DEFAULT_MXFAST / element_size;
            n += !n;
        }
    } else {
        if (ckd_add(&n, n, (n >> 1) + 1U)) xalloc_die();
    }
    pointer = xreallocarray(pointer, n, element_size);
    *capacity = n;
    return pointer;
}

char* xcharalloc(size_t count) {
    return xmalloc(count);
}

void* xmemdup(const void* source, size_t size) {
    void* copy = xmalloc(size);
    if (size) memcpy(copy, source, size);
    return copy;
}

char* xstrdup(const char* string) {
    return xmemdup(string, strlen(string) + 1U);
}

#include "fadvise.h"
void fdadvise(int fd, off_t offset, off_t len, fadvice_t advice) {
    (void)fd; (void)offset; (void)len; (void)advice;
}
void fadvise(FILE* fp, fadvice_t advice) {
    (void)fp; (void)advice;
}

#include <fcntl.h>
#include <stdarg.h>

int open_safer(const char* path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    return open(path, flags, mode);
}

char* ximemdup0(const void* source, idx_t size) {
    if (size < 0) xalloc_die();
    char* copy = ximalloc(size + 1);
    if (size > 0) memcpy(copy, source, (size_t)size);
    copy[size] = '\0';
    return copy;
}

double c_strtod(const char* string, char** end) {
    return strtod(string, end);
}

void __fseterr(FILE* stream);
void fseterr(FILE* stream) {
    __fseterr(stream);
}

int close_stream(FILE* stream) {
    int prev_fail = ferror(stream);
    int fclose_fail = fclose(stream) != 0;
    if (prev_fail || fclose_fail) {
        if (!fclose_fail) errno = 0;
        return EOF;
    }
    return 0;
}

#include "memcmp2.h"
#include "xmemcoll.h"

int xmemcoll(char* s1, size_t s1len, char* s2, size_t s2len) {
    errno = 0;
    return memcmp2(s1, s1len, s2, s2len);
}

int xmemcoll0(const char* s1, size_t s1size, const char* s2, size_t s2size) {
    errno = 0;
    return memcmp2(s1, s1size, s2, s2size);
}

void* mempcpy(void* destination, const void* source, size_t size) {
    if (size) memcpy(destination, source, size);
    return (unsigned char*)destination + size;
}

#include <ctype.h>
#include <fcntl.h>
#include <locale.h>
#include <sys/random.h>
#include "unicodeio.h"
#include "randread.h"
#include "xstrtod.h"

long double strtold(const char* string, char** end) {
    if (!string) {
        if (end) *end = NULL;
        return 0.0L;
    }
    const char* cursor = string;
    while (isspace((unsigned char)*cursor)) cursor++;
    int negative = 0;
    if (*cursor == '-') { negative = 1; cursor++; }
    else if (*cursor == '+') cursor++;

    if ((cursor[0] == 'i' || cursor[0] == 'I')
        && (cursor[1] == 'n' || cursor[1] == 'N')
        && (cursor[2] == 'f' || cursor[2] == 'F')) {
        cursor += 3;
        if ((cursor[0] == 'i' || cursor[0] == 'I')
            && (cursor[1] == 'n' || cursor[1] == 'N')
            && (cursor[2] == 'i' || cursor[2] == 'I')
            && (cursor[3] == 't' || cursor[3] == 'T')
            && (cursor[4] == 'y' || cursor[4] == 'Y')) {
            cursor += 5;
        }
        if (end) *end = (char*)cursor;
        return negative ? -__builtin_infl() : __builtin_infl();
    }
    if ((cursor[0] == 'n' || cursor[0] == 'N')
        && (cursor[1] == 'a' || cursor[1] == 'A')
        && (cursor[2] == 'n' || cursor[2] == 'N')) {
        cursor += 3;
        if (end) *end = (char*)cursor;
        return __builtin_nanl("");
    }

    if (cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X')) {
        const char* p = cursor + 2;
        long double value = 0.0L;
        int saw_digit = 0;
        while (isxdigit((unsigned char)*p)) {
            int d = (*p <= '9') ? (*p - '0') : (tolower((unsigned char)*p) - 'a' + 10);
            value = value * 16.0L + (long double)d;
            p++;
            saw_digit = 1;
        }
        if (*p == '.') {
            p++;
            long double frac = 1.0L / 16.0L;
            while (isxdigit((unsigned char)*p)) {
                int d = (*p <= '9') ? (*p - '0') : (tolower((unsigned char)*p) - 'a' + 10);
                value += (long double)d * frac;
                frac *= (1.0L / 16.0L);
                p++;
                saw_digit = 1;
            }
        }
        if (!saw_digit) {
            if (end) *end = (char*)string;
            return 0.0L;
        }
        if (*p == 'p' || *p == 'P') {
            p++;
            int esign = 1;
            if (*p == '-') { esign = -1; p++; }
            else if (*p == '+') p++;
            int exp2 = 0;
            while (isdigit((unsigned char)*p)) {
                if (exp2 < 100000) exp2 = exp2 * 10 + (*p - '0');
                p++;
            }
            exp2 *= esign;
            while (exp2 > 0) { value *= 2.0L; exp2--; }
            while (exp2 < 0) { value *= 0.5L; exp2++; }
        }
        if (end) *end = (char*)p;
        return negative ? -value : value;
    }

    const char* p = cursor;
    long double value = 0.0L;
    int saw_digit = 0;
    while (isdigit((unsigned char)*p)) {
        value = value * 10.0L + (long double)(*p - '0');
        p++;
        saw_digit = 1;
    }
    if (*p == '.') {
        p++;
        long double frac = 0.1L;
        while (isdigit((unsigned char)*p)) {
            value += (long double)(*p - '0') * frac;
            frac *= 0.1L;
            p++;
            saw_digit = 1;
        }
    }
    if (!saw_digit) {
        if (end) *end = (char*)string;
        return 0.0L;
    }
    if (*p == 'e' || *p == 'E') {
        const char* ep = p + 1;
        int esign = 1;
        if (*ep == '-') { esign = -1; ep++; }
        else if (*ep == '+') ep++;
        if (isdigit((unsigned char)*ep)) {
            int exp10 = 0;
            while (isdigit((unsigned char)*ep)) {
                if (exp10 < 100000) exp10 = exp10 * 10 + (*ep - '0');
                ep++;
            }
            p = ep;
            exp10 *= esign;
            while (exp10 >= 10) { value *= 1e10L; exp10 -= 10; }
            while (exp10 > 0) { value *= 10.0L; exp10--; }
            while (exp10 <= -10) { value *= 1e-10L; exp10 += 10; }
            while (exp10 < 0) { value *= 0.1L; exp10++; }
        }
    }
    if (end) *end = (char*)p;
    return negative ? -value : value;
}

long double c_strtold(const char* string, char** end) {
    return strtold(string, end);
}

long double cl_strtold(const char* string, char** end) {
    return strtold(string, end);
}

bool xstrtold(const char* str, const char** ptr, long double* result,
              long double (*convert)(const char*, char**)) {
    char* terminator = NULL;
    errno = 0;
    long double val = convert(str, &terminator);
    bool ok = true;
    if (terminator == str) ok = false;
    else if (!ptr && *terminator != '\0') ok = false;
    else if (val != 0.0L && errno == ERANGE) ok = false;
    if (ptr) *ptr = terminator;
    *result = val;
    return ok;
}

void print_unicode_char(FILE* out, unsigned int code, int exit_on_error) {
    (void)exit_on_error;
    if (code < 0x80U) {
        fputc((int)code, out);
    } else if (code <= 0xffffU) {
        fprintf(out, "\\u%04x", code);
    } else {
        fprintf(out, "\\U%08x", code);
    }
}

int settime(const struct timespec* ts) {
    (void)ts;
    errno = EPERM;
    return -1;
}

int pipe2(int fds[2], int flags) {
    if (pipe(fds) != 0) return -1;
    if (flags & O_CLOEXEC) {
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    }
    return 0;
}

struct randread_source {
    FILE* fp;
};

struct randread_source* randread_new(const char* name, size_t bytes_bound) {
    (void)bytes_bound;
    struct randread_source* s = xmalloc(sizeof(*s));
    s->fp = name ? fopen(name, "rb") : NULL;
    if (name && !s->fp) {
        free(s);
        return NULL;
    }
    return s;
}

void randread(struct randread_source* s, void* buf, size_t size) {
    if (!size) return;
    if (s && s->fp) {
        if (fread(buf, 1U, size, s->fp) == size) return;
        error(EXIT_FAILURE, ferror(s->fp) ? errno : 0, "failed to read random source");
        abort();
    }
    unsigned char* out = (unsigned char*)buf;
    size_t done = 0;
    while (done < size) {
        size_t chunk = size - done;
        if (chunk <= 256U) {
            if (getentropy(out + done, chunk) == 0) {
                done += chunk;
                continue;
            }
            if (errno == EINTR) continue;
        } else {
            ssize_t n = getrandom(out + done, chunk, 0);
            if (n > 0) {
                done += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
        }
        error(EXIT_FAILURE, errno, "cannot obtain random bytes");
        abort();
    }
}

int randread_free(struct randread_source* s) {
    if (!s) return 0;
    int rc = s->fp ? fclose(s->fp) : 0;
    free(s);
    return rc;
}

struct lconv* localeconv(void) {
    static struct lconv c_locale = {
        .decimal_point = ".",
        .thousands_sep = "",
        .grouping = "",
        .int_curr_symbol = "",
        .currency_symbol = "",
        .mon_decimal_point = "",
        .mon_thousands_sep = "",
        .mon_grouping = "",
        .positive_sign = "",
        .negative_sign = "",
        .int_frac_digits = CHAR_MAX,
        .frac_digits = CHAR_MAX,
        .p_cs_precedes = CHAR_MAX,
        .p_sep_by_space = CHAR_MAX,
        .n_cs_precedes = CHAR_MAX,
        .n_sep_by_space = CHAR_MAX,
        .p_sign_posn = CHAR_MAX,
        .n_sign_posn = CHAR_MAX,
    };
    return &c_locale;
}

int euidaccess(const char* path, int mode) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    (void)mode;
    return 0;
}

const char* locale_charset(void) {
    return "ASCII";
}

const char* gl_locale_name_unsafe(int category, const char* categoryname) {
    (void)category;
    (void)categoryname;
    return "C";
}

void prog_fprintf(FILE* fp, const char* fmt, ...) {
    fprintf(fp, "%s: ", program_name);
    va_list args;
    va_start(args, fmt);
    vfprintf(fp, fmt, args);
    va_end(args);
    fputc('\n', fp);
}

DIR* opendirat(int dir_fd, const char* dir, int extra_flags, int* pnew_fd) {
    int open_flags = O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOCTTY | O_NONBLOCK | extra_flags;
    int new_fd = openat(dir_fd, dir, open_flags);
    if (new_fd < 0) return NULL;
    DIR* dirp = fdopendir(new_fd);
    if (dirp) {
        *pnew_fd = new_fd;
    } else {
        int saved = errno;
        close(new_fd);
        errno = saved;
    }
    return dirp;
}

const char* c_file_type(const struct stat* st) {
    if (S_ISREG(st->st_mode)) return st->st_size == 0 ? "regular empty file" : "regular file";
    if (S_ISDIR(st->st_mode)) return "directory";
    if (S_ISLNK(st->st_mode)) return "symbolic link";
    if (S_ISFIFO(st->st_mode)) return "fifo";
    if (S_ISCHR(st->st_mode)) return "character special file";
    if (S_ISBLK(st->st_mode)) return "block special file";
    return "weird file";
}

#include "acl.h"

bool acl_errno_valid(int err) {
    return err != ENOSYS && err != ENOTSUP && err != EOPNOTSUPP;
}

int file_has_acl(const char* name, const struct stat* st) {
    (void)name; (void)st;
    return 0;
}

int file_has_aclinfo(const char* restrict name, struct aclinfo* restrict ai, int flags) {
    (void)name; (void)flags;
    memset(ai, 0, sizeof(*ai));
    return 0;
}

int fdfile_has_aclinfo(int desc, const char* restrict name, struct aclinfo* restrict ai, int flags) {
    (void)desc; (void)name; (void)flags;
    memset(ai, 0, sizeof(*ai));
    return 0;
}

int chmod_or_fchmod(const char* name, int desc, mode_t mode) {
    return desc >= 0 ? fchmod(desc, mode) : chmod(name, mode);
}

int qset_acl(const char* name, int desc, mode_t mode) {
    return chmod_or_fchmod(name, desc, mode);
}

int xset_acl(const char* name, int desc, mode_t mode) {
    int rc = qset_acl(name, desc, mode);
    if (rc != 0) error(0, errno, "setting permissions for %s", quote(name));
    return rc;
}

int qcopy_acl(const char* src, int sfd, const char* dst, int dfd, mode_t mode) {
    (void)src; (void)sfd;
    return qset_acl(dst, dfd, mode);
}

int xcopy_acl(const char* src, int sfd, const char* dst, int dfd, mode_t mode) {
    int rc = qcopy_acl(src, sfd, dst, dfd, mode);
    if (rc != 0) error(0, errno, "preserving permissions for %s", quote(dst));
    return rc;
}

void* ximemdup(const void* source, idx_t size) {
    return xmemdup(source, (size_t)size);
}

long pathconf(const char* path, int name) {
    (void)path; (void)name;
    errno = EINVAL;
    return -1;
}

long fpathconf(int fd, int name) {
    (void)fd; (void)name;
    errno = EINVAL;
    return -1;
}

size_t hash_pjw(const void* x, size_t tablesize) {
    const char* s;
    size_t h = 0;
    for (s = x; *s; s++) {
        h = (unsigned char)*s + ((h << 9) | (h >> (sizeof(size_t) * 8U - 9U)));
    }
    return h % tablesize;
}

char* find_mount_point(const char* file, const struct stat* file_stat) {
    (void)file;
    (void)file_stat;
    return NULL;
}

struct mount_entry* read_file_system_list(bool need_fs_type) {
    (void)need_fs_type;
    return NULL;
}
