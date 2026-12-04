#include "silt-text.h"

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

void silt_fseterr(FILE* stream);
void fseterr(FILE* stream) {
    silt_fseterr(stream);
}
