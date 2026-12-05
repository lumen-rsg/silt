#include "stdio_internal.h"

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

int fgetc(FILE* stream) {
    SiltStream* state = silt_stream_state(stream);
    if (state->ungetc_byte >= 0) {
        int byte = state->ungetc_byte;
        state->ungetc_byte = -1;
        state->eof = 0;
        return byte;
    }
    if (state->rpos < state->rlen) {
        return state->rbuf[state->rpos++];
    }
    if (silt_refill_read_buffer(state) <= 0) return EOF;
    return state->rbuf[state->rpos++];
}

int getc(FILE* stream) { return fgetc(stream); }
int getchar(void) { return fgetc(stdin); }

int ungetc(int character, FILE* stream) {
    SiltStream* state = silt_stream_state(stream);
    if (character == EOF || state->ungetc_byte >= 0) return EOF;
    state->ungetc_byte = (unsigned char)character;
    state->eof = 0;
    return state->ungetc_byte;
}

size_t fread(void* data, size_t size, size_t count, FILE* stream) {
    if (size == 0 || count == 0) return 0;
    SiltStream* state = silt_stream_state(stream);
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
            if (silt_refill_read_buffer(state) <= 0) break;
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

size_t fwrite(const void* data, size_t size, size_t count, FILE* stream) {
    if (size == 0 || count == 0) return 0;
    SiltStream* state = silt_stream_state(stream);
    if (count > SIZE_MAX / size) {
        errno = EOVERFLOW;
        state->error = 1;
        return 0;
    }
    size_t bytes = size * count;
    if (state->is_memstream) {
        if (bytes > SIZE_MAX - state->mem_len - 1U) {
            errno = ENOMEM;
            state->error = 1;
            return 0;
        }
        size_t needed = state->mem_len + bytes + 1U;
        if (needed > state->mem_cap) {
            size_t new_cap = state->mem_cap ? state->mem_cap : 64U;
            while (new_cap < needed) {
                if (new_cap > SIZE_MAX / 2U) {
                    new_cap = needed;
                    break;
                }
                new_cap *= 2U;
            }
            char* grown = realloc(state->mem_buf, new_cap);
            if (!grown) {
                errno = ENOMEM;
                state->error = 1;
                return 0;
            }
            state->mem_buf = grown;
            state->mem_cap = new_cap;
        }
        if (bytes > 0) memcpy(state->mem_buf + state->mem_len, data, bytes);
        state->mem_len += bytes;
        state->mem_buf[state->mem_len] = '\0';
        if (state->mem_bufp) *state->mem_bufp = state->mem_buf;
        if (state->mem_sizep) *state->mem_sizep = state->mem_len;
        return count;
    }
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
    SiltStream* state = silt_stream_state(stream);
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
