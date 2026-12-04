#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct SiltStream {
    FILE opaque;
    int descriptor;
    int error;
    int eof;
    int ungetc_byte;
    int dynamic;
    size_t rpos;
    size_t rlen;
    unsigned char rbuf[4096];
    struct SiltStream* next;
} SiltStream;

static SiltStream g_streams[3] = {
    { .descriptor = 0, .ungetc_byte = -1 },
    { .descriptor = 1, .ungetc_byte = -1 },
    { .descriptor = 2, .ungetc_byte = -1 },
};
static SiltStream* g_dynamic_streams;

FILE* stdin = &g_streams[0].opaque;
FILE* stdout = &g_streams[1].opaque;
FILE* stderr = &g_streams[2].opaque;

// FILE remains opaque: no newlib stream member or reentrancy object is consulted.
static SiltStream* stream_state(FILE* stream) {
    for (unsigned index = 0; index < 3; index++) {
        if (stream == &g_streams[index].opaque) return &g_streams[index];
    }
    for (SiltStream* node = g_dynamic_streams; node; node = node->next) {
        if (stream == &node->opaque) return node;
    }
    abort();
}

static int parse_open_mode(const char* mode, int* out_flags) {
    if (!mode || !mode[0]) return -1;
    int base = 0;
    int plus = 0;
    int excl = 0;
    int cloexec = 0;
    switch (mode[0]) {
        case 'r': base = O_RDONLY; break;
        case 'w': base = O_WRONLY | O_CREAT | O_TRUNC; break;
        case 'a': base = O_WRONLY | O_CREAT | O_APPEND; break;
        default: return -1;
    }
    for (size_t index = 1; mode[index]; index++) {
        switch (mode[index]) {
            case '+': plus = 1; break;
            case 'b': case 't': break;
            case 'e': cloexec = 1; break;
            case 'x': excl = 1; break;
            default: return -1;
        }
    }
    if (plus) base = (base & ~(O_RDONLY | O_WRONLY)) | O_RDWR;
    if (excl) {
        if (mode[0] == 'r') return -1;
        base |= O_EXCL;
    }
    if (cloexec) base |= O_CLOEXEC;
    *out_flags = base;
    return 0;
}

static void reset_stream_buffers(SiltStream* state) {
    state->error = 0;
    state->eof = 0;
    state->ungetc_byte = -1;
    state->rpos = 0;
    state->rlen = 0;
}

static int refill_read_buffer(SiltStream* state) {
    if (state->descriptor < 0) {
        errno = EBADF;
        state->error = 1;
        return -1;
    }
    for (;;) {
        ssize_t count = read(state->descriptor, state->rbuf, sizeof(state->rbuf));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            state->error = 1;
            return -1;
        }
        if (count == 0) {
            state->eof = 1;
            return 0;
        }
        state->rpos = 0;
        state->rlen = (size_t)count;
        return 1;
    }
}

int fileno(FILE* stream) {
    SiltStream* state = stream_state(stream);
    if (state->descriptor < 0) { errno = EBADF; return -1; }
    return state->descriptor;
}

int ferror(FILE* stream) { return stream_state(stream)->error != 0; }
int feof(FILE* stream) { return stream_state(stream)->eof != 0; }
void silt_fseterr(FILE* stream) { stream_state(stream)->error = 1; }

int vasprintf(char** out, const char* format, va_list arguments) {
    if (!out || !format) {
        if (out) *out = NULL;
        errno = EINVAL;
        return -1;
    }
    va_list copy;
    va_copy(copy, arguments);
    int needed = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (needed < 0) {
        *out = NULL;
        return -1;
    }
    size_t size = (size_t)needed + 1U;
    char* buffer = malloc(size);
    if (!buffer) {
        *out = NULL;
        errno = ENOMEM;
        return -1;
    }
    int written = vsnprintf(buffer, size, format, arguments);
    if (written < 0) {
        free(buffer);
        *out = NULL;
        return -1;
    }
    *out = buffer;
    return written;
}

int asprintf(char** out, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vasprintf(out, format, arguments);
    va_end(arguments);
    return result;
}

void clearerr(FILE* stream) {
    SiltStream* state = stream_state(stream);
    state->error = 0;
    state->eof = 0;
}

int fflush(FILE* stream) {
    // Output is unbuffered. A prior error remains sticky without failing fflush.
    if (!stream) return 0;
    if (stream_state(stream)->descriptor < 0) { errno = EBADF; return EOF; }
    return 0;
}

int fclose(FILE* stream) {
    SiltStream* state = stream_state(stream);
    int result = close(state->descriptor);
    state->descriptor = -1;
    if (state->dynamic) {
        if (g_dynamic_streams == state) {
            g_dynamic_streams = state->next;
        } else {
            for (SiltStream* prev = g_dynamic_streams; prev; prev = prev->next) {
                if (prev->next == state) {
                    prev->next = state->next;
                    break;
                }
            }
        }
        free(state);
        return result < 0 ? EOF : 0;
    }
    if (result < 0) { state->error = 1; return EOF; }
    return 0;
}

FILE* fdopen(int descriptor, const char* mode) {
    int flags = 0;
    if (descriptor < 0) {
        errno = EBADF;
        return NULL;
    }
    if (parse_open_mode(mode, &flags) < 0) {
        errno = EINVAL;
        return NULL;
    }
    SiltStream* state = calloc(1U, sizeof(*state));
    if (!state) {
        errno = ENOMEM;
        return NULL;
    }
    state->descriptor = descriptor;
    state->ungetc_byte = -1;
    state->dynamic = 1;
    state->next = g_dynamic_streams;
    g_dynamic_streams = state;
    return &state->opaque;
}

FILE* fopen(const char* path, const char* mode) {
    int flags = 0;
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    if (parse_open_mode(mode, &flags) < 0) {
        errno = EINVAL;
        return NULL;
    }
    int descriptor = open(path, flags, 0666);
    if (descriptor < 0) return NULL;
    FILE* stream = fdopen(descriptor, mode);
    if (!stream) {
        int saved_errno = errno;
        close(descriptor);
        errno = saved_errno;
    }
    return stream;
}

FILE* freopen(const char* path, const char* mode, FILE* stream) {
    if (!stream) {
        errno = EINVAL;
        return NULL;
    }
    SiltStream* state = stream_state(stream);
    int flags = 0;
    if (parse_open_mode(mode, &flags) < 0) {
        errno = EINVAL;
        return NULL;
    }
    if (state->descriptor >= 0) {
        close(state->descriptor);
        state->descriptor = -1;
    }
    reset_stream_buffers(state);
    if (!path) {
        errno = EBADF;
        return NULL;
    }
    int descriptor = open(path, flags, 0666);
    if (descriptor < 0) return NULL;
    state->descriptor = descriptor;
    return stream;
}

int fgetc(FILE* stream) {
    SiltStream* state = stream_state(stream);
    if (state->ungetc_byte >= 0) {
        int byte = state->ungetc_byte;
        state->ungetc_byte = -1;
        state->eof = 0;
        return byte;
    }
    if (state->rpos < state->rlen) {
        return state->rbuf[state->rpos++];
    }
    if (refill_read_buffer(state) <= 0) return EOF;
    return state->rbuf[state->rpos++];
}

int getc(FILE* stream) { return fgetc(stream); }
int getchar(void) { return fgetc(stdin); }

int ungetc(int character, FILE* stream) {
    SiltStream* state = stream_state(stream);
    if (character == EOF || state->ungetc_byte >= 0) return EOF;
    state->ungetc_byte = (unsigned char)character;
    state->eof = 0;
    return state->ungetc_byte;
}

size_t fread(void* data, size_t size, size_t count, FILE* stream) {
    if (size == 0 || count == 0) return 0;
    SiltStream* state = stream_state(stream);
    if (count > SIZE_MAX / size) {
        errno = EOVERFLOW;
        state->error = 1;
        return 0;
    }
    size_t total = size * count;
    size_t copied = 0;
    unsigned char* out = data;

    if (state->ungetc_byte >= 0 && copied < total) {
        out[copied++] = (unsigned char)state->ungetc_byte;
        state->ungetc_byte = -1;
    }
    while (copied < total) {
        if (state->rpos < state->rlen) {
            size_t avail = state->rlen - state->rpos;
            size_t take = total - copied;
            if (take > avail) take = avail;
            memcpy(out + copied, state->rbuf + state->rpos, take);
            state->rpos += take;
            copied += take;
            continue;
        }
        size_t remaining = total - copied;
        if (remaining >= sizeof(state->rbuf)) {
            if (state->descriptor < 0) {
                errno = EBADF;
                state->error = 1;
                break;
            }
            ssize_t got = read(state->descriptor, out + copied, remaining);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) { state->error = 1; break; }
            if (got == 0) { state->eof = 1; break; }
            copied += (size_t)got;
        } else {
            if (refill_read_buffer(state) <= 0) break;
        }
    }
    return copied / size;
}

char* fgets(char* buffer, int size, FILE* stream) {
    if (!buffer || size <= 0) return NULL;
    int index = 0;
    while (index + 1 < size) {
        int ch = fgetc(stream);
        if (ch == EOF) break;
        buffer[index++] = (char)ch;
        if (ch == '\n') break;
    }
    if (index == 0) return NULL;
    buffer[index] = '\0';
    return buffer;
}

ssize_t getdelim(char** lineptr, size_t* capacity, int delimiter, FILE* stream) {
    if (!lineptr || !capacity || !stream) {
        errno = EINVAL;
        return -1;
    }
    if (!*lineptr || *capacity == 0) {
        size_t initial = 128U;
        char* fresh = malloc(initial);
        if (!fresh) { errno = ENOMEM; return -1; }
        *lineptr = fresh;
        *capacity = initial;
    }
    size_t length = 0;
    for (;;) {
        int ch = fgetc(stream);
        if (ch == EOF) {
            if (length == 0 || ferror(stream)) return -1;
            break;
        }
        if (length + 2U > *capacity) {
            if (*capacity > SIZE_MAX / 2U) { errno = ENOMEM; return -1; }
            size_t next_cap = *capacity * 2U;
            char* grown = realloc(*lineptr, next_cap);
            if (!grown) { errno = ENOMEM; return -1; }
            *lineptr = grown;
            *capacity = next_cap;
        }
        (*lineptr)[length++] = (char)ch;
        if (ch == delimiter) break;
    }
    (*lineptr)[length] = '\0';
    return (ssize_t)length;
}

ssize_t getline(char** lineptr, size_t* capacity, FILE* stream) {
    return getdelim(lineptr, capacity, '\n', stream);
}

int fseeko(FILE* stream, off_t offset, int whence) {
    SiltStream* state = stream_state(stream);
    if (state->descriptor < 0) { errno = EBADF; return -1; }
    if (whence == SEEK_CUR) {
        size_t buffered = (state->rlen - state->rpos) + (state->ungetc_byte >= 0 ? 1U : 0U);
        offset -= (off_t)buffered;
    }
    off_t result = lseek(state->descriptor, offset, whence);
    if (result < 0) return -1;
    state->rpos = 0;
    state->rlen = 0;
    state->ungetc_byte = -1;
    state->eof = 0;
    return 0;
}

int fseek(FILE* stream, long offset, int whence) {
    return fseeko(stream, (off_t)offset, whence);
}

off_t ftello(FILE* stream) {
    SiltStream* state = stream_state(stream);
    if (state->descriptor < 0) { errno = EBADF; return -1; }
    off_t pos = lseek(state->descriptor, 0, SEEK_CUR);
    if (pos < 0) return -1;
    size_t buffered = (state->rlen - state->rpos) + (state->ungetc_byte >= 0 ? 1U : 0U);
    return pos - (off_t)buffered;
}

long ftell(FILE* stream) {
    off_t pos = ftello(stream);
    if (pos < 0) return -1L;
    if (pos > LONG_MAX) { errno = EOVERFLOW; return -1L; }
    return (long)pos;
}

void rewind(FILE* stream) {
    (void)fseeko(stream, 0, SEEK_SET);
    clearerr(stream);
}

int setvbuf(FILE* stream, char* buffer, int mode, size_t size) {
    (void)buffer;
    (void)size;
    (void)stream_state(stream);
    if (mode != _IONBF && mode != _IOLBF && mode != _IOFBF) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

size_t fwrite(const void* data, size_t size, size_t count, FILE* stream) {
    if (size == 0 || count == 0) return 0;
    SiltStream* state = stream_state(stream);
    if (count > SIZE_MAX / size) {
        errno = EOVERFLOW;
        state->error = 1;
        return 0;
    }
    size_t bytes = size * count;
    size_t written = 0;
    while (written < bytes) {
        ssize_t result = write(state->descriptor, (const char*)data + written, bytes - written);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            if (result == 0) errno = EIO;
            state->error = 1;
            break;
        }
        written += (size_t)result;
    }
    return written / size;
}

int fputc(int character, FILE* stream) {
    unsigned char byte = (unsigned char)character;
    return fwrite(&byte, 1, 1, stream) == 1 ? byte : EOF;
}

int putc(int character, FILE* stream) { return fputc(character, stream); }
int putchar(int character) { return fputc(character, stdout); }
int fputs(const char* text, FILE* stream) {
    size_t size = strlen(text);
    return fwrite(text, 1, size, stream) == size ? 0 : EOF;
}

int puts(const char* text) {
    if (fputs(text, stdout) == EOF) return EOF;
    return fputc('\n', stdout) == EOF ? EOF : 0;
}

int vfprintf(FILE* stream, const char* format, va_list arguments) {
    SiltStream* state = stream_state(stream);
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (length < 0) { state->error = 1; return -1; }
    char local[256];
    char* output = (size_t)length < sizeof(local) ? local : malloc((size_t)length + 1U);
    if (!output) { errno = ENOMEM; state->error = 1; return -1; }
    vsnprintf(output, (size_t)length + 1U, format, arguments);
    size_t written = fwrite(output, 1, (size_t)length, stream);
    if (output != local) free(output);
    return written == (size_t)length ? length : -1;
}

int fprintf(FILE* stream, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vfprintf(stream, format, arguments);
    va_end(arguments);
    return result;
}

int printf(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vfprintf(stdout, format, arguments);
    va_end(arguments);
    return result;
}

int vprintf(const char* format, va_list arguments) {
    return vfprintf(stdout, format, arguments);
}

void perror(const char* prefix) {
    const char* message = strerror(errno);
    if (prefix && *prefix) {
        fprintf(stderr, "%s: %s\n", prefix, message);
    } else {
        fprintf(stderr, "%s\n", message);
    }
}

int fscanf(FILE* stream, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int assigned = 0;
    int ch = fgetc(stream);
    while (*format) {
        if (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') {
            while (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') format++;
            while (ch != -1 && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) ch = fgetc(stream);
            continue;
        }
        if (*format != '%') {
            if (ch != (unsigned char)*format) break;
            ch = fgetc(stream);
            format++;
            continue;
        }
        format++;
        int is_long = 0;
        while (*format == 'l') {
            is_long++;
            format++;
        }
        if (*format == 'u' || *format == 'd' || *format == 'x' || *format == 'o') {
            char spec = *format++;
            int base = spec == 'x' ? 16 : (spec == 'o' ? 8 : 10);
            while (ch != -1 && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) ch = fgetc(stream);
            if (ch == -1) {
                if (assigned == 0) assigned = -1;
                break;
            }
            char numbuf[64];
            size_t len = 0;
            if ((ch == '-' || ch == '+') && spec == 'd' && len + 1U < sizeof(numbuf)) {
                numbuf[len++] = (char)ch;
                ch = fgetc(stream);
            }
            while (ch != -1 && len + 1U < sizeof(numbuf)) {
                int valid = (ch >= '0' && ch <= '9')
                    || (base == 16 && ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')));
                if (!valid || (base == 8 && ch > '7')) break;
                numbuf[len++] = (char)ch;
                ch = fgetc(stream);
            }
            if (len == 0 || (len == 1 && (numbuf[0] == '-' || numbuf[0] == '+'))) break;
            numbuf[len] = '\0';
            if (spec == 'd') {
                long long v = strtoll(numbuf, NULL, base);
                if (is_long >= 2) *va_arg(args, long long*) = v;
                else if (is_long == 1) *va_arg(args, long*) = (long)v;
                else *va_arg(args, int*) = (int)v;
            } else {
                unsigned long long v = strtoull(numbuf, NULL, base);
                if (is_long >= 2) *va_arg(args, unsigned long long*) = v;
                else if (is_long == 1) *va_arg(args, unsigned long*) = (unsigned long)v;
                else *va_arg(args, unsigned int*) = (unsigned int)v;
            }
            assigned++;
        } else {
            break;
        }
    }
    if (ch != -1) ungetc(ch, stream);
    va_end(args);
    return assigned;
}

static int scan_in_set(unsigned char ch, const char* pat, size_t pat_len, int negate) {
    int match = 0;
    for (size_t i = 0; i < pat_len; i++) {
        if (i + 2U < pat_len && pat[i + 1U] == '-') {
            unsigned char lo = (unsigned char)pat[i];
            unsigned char hi = (unsigned char)pat[i + 2U];
            if (ch >= lo && ch <= hi) match = 1;
            i += 2U;
        } else if (ch == (unsigned char)pat[i]) {
            match = 1;
        }
    }
    return negate ? !match : match;
}

int sscanf(const char* input, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const char* cursor = input;
    int assigned = 0;
    while (*format) {
        if (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') {
            while (*format == ' ' || *format == '\t' || *format == '\n' || *format == '\r') format++;
            while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r') cursor++;
            continue;
        }
        if (*format != '%') {
            if (*cursor != *format) break;
            cursor++;
            format++;
            continue;
        }
        format++;
        if (*format == '%') {
            if (*cursor != '%') break;
            cursor++;
            format++;
            continue;
        }
        int suppress = 0;
        if (*format == '*') {
            suppress = 1;
            format++;
        }
        size_t width = 0;
        while (*format >= '0' && *format <= '9') {
            width = width * 10U + (size_t)(*format - '0');
            format++;
        }
        int is_long = 0;
        while (*format == 'l') {
            is_long++;
            format++;
        }
        if (*format == 'n') {
            format++;
            if (!suppress) *va_arg(args, int*) = (int)(cursor - input);
            continue;
        }
        if (*format == 'c') {
            format++;
            size_t count = width ? width : 1U;
            char* dst = suppress ? NULL : va_arg(args, char*);
            size_t i = 0;
            while (i < count && *cursor) {
                if (dst) dst[i] = *cursor;
                cursor++;
                i++;
            }
            if (i < count) {
                if (assigned == 0 && !*cursor) assigned = -1;
                break;
            }
            if (!suppress) assigned++;
            continue;
        }
        if (*format == '[') {
            format++;
            int negate = 0;
            if (*format == '^') {
                negate = 1;
                format++;
            }
            const char* pat = format;
            if (*format == ']') format++;
            while (*format && *format != ']') format++;
            if (*format != ']') break;
            size_t pat_len = (size_t)(format - pat);
            format++;
            if (!*cursor) {
                if (assigned == 0) assigned = -1;
                break;
            }
            char* dst = suppress ? NULL : va_arg(args, char*);
            size_t len = 0;
            while (*cursor && (width == 0 || len < width)
                   && scan_in_set((unsigned char)*cursor, pat, pat_len, negate)) {
                if (dst) dst[len] = *cursor;
                cursor++;
                len++;
            }
            if (len == 0) break;
            if (dst) dst[len] = '\0';
            if (!suppress) assigned++;
            continue;
        }
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r') cursor++;
        if (!*cursor) {
            if (assigned == 0) assigned = -1;
            break;
        }
        if (*format == 's') {
            format++;
            char* dst = suppress ? NULL : va_arg(args, char*);
            size_t len = 0;
            while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\n' && *cursor != '\r'
                   && (width == 0 || len < width)) {
                if (dst) dst[len] = *cursor;
                cursor++;
                len++;
            }
            if (len == 0) break;
            if (dst) dst[len] = '\0';
            if (!suppress) assigned++;
            continue;
        }
        if (*format == 'd' || *format == 'i' || *format == 'u' || *format == 'x' || *format == 'X' || *format == 'o') {
            char spec = *format++;
            int base = (spec == 'x' || spec == 'X') ? 16 : (spec == 'o' ? 8 : (spec == 'i' ? 0 : 10));
            char numbuf[64];
            size_t len = 0;
            if ((*cursor == '-' || *cursor == '+') && (width == 0 || len < width) && len + 1U < sizeof(numbuf)) {
                numbuf[len++] = *cursor++;
            }
            while (*cursor && (width == 0 || len < width) && len + 1U < sizeof(numbuf)) {
                char c = *cursor;
                int valid = (c >= '0' && c <= '9')
                    || ((base == 16 || base == 0) && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == 'x' || c == 'X'));
                if (!valid) break;
                numbuf[len++] = c;
                cursor++;
            }
            if (len == 0 || (len == 1 && (numbuf[0] == '-' || numbuf[0] == '+'))) break;
            numbuf[len] = '\0';
            if (!suppress) {
                if (spec == 'd' || spec == 'i') {
                    long long v = strtoll(numbuf, NULL, base);
                    if (is_long >= 2) *va_arg(args, long long*) = v;
                    else if (is_long == 1) *va_arg(args, long*) = (long)v;
                    else *va_arg(args, int*) = (int)v;
                } else {
                    unsigned long long v = strtoull(numbuf, NULL, base);
                    if (is_long >= 2) *va_arg(args, unsigned long long*) = v;
                    else if (is_long == 1) *va_arg(args, unsigned long*) = (unsigned long)v;
                    else *va_arg(args, unsigned int*) = (unsigned int)v;
                }
                assigned++;
            }
            continue;
        }
        break;
    }
    va_end(args);
    return assigned;
}
