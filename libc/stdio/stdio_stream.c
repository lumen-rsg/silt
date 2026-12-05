#include "stdio_internal.h"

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
SiltStream* silt_stream_state(FILE* stream) {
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

void silt_reset_stream_buffers(SiltStream* state) {
    state->error = 0;
    state->eof = 0;
    state->ungetc_byte = -1;
    state->rpos = 0;
    state->rlen = 0;
}

int silt_refill_read_buffer(SiltStream* state) {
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
    SiltStream* state = silt_stream_state(stream);
    if (state->descriptor < 0) { errno = EBADF; return -1; }
    return state->descriptor;
}

int ferror(FILE* stream) { return silt_stream_state(stream)->error != 0; }
int feof(FILE* stream) { return silt_stream_state(stream)->eof != 0; }
void silt_fseterr(FILE* stream) { silt_stream_state(stream)->error = 1; }

void clearerr(FILE* stream) {
    SiltStream* state = silt_stream_state(stream);
    state->error = 0;
    state->eof = 0;
}

int fflush(FILE* stream) {
    // Output is unbuffered. A prior error remains sticky without failing fflush.
    if (!stream) return 0;
    SiltStream* state = silt_stream_state(stream);
    if (state->is_memstream) {
        if (state->mem_bufp) *state->mem_bufp = state->mem_buf;
        if (state->mem_sizep) *state->mem_sizep = state->mem_len;
        return 0;
    }
    if (state->descriptor < 0) { errno = EBADF; return EOF; }
    return 0;
}

int fclose(FILE* stream) {
    SiltStream* state = silt_stream_state(stream);
    int result = 0;
    if (state->is_memstream) {
        if (state->mem_bufp) *state->mem_bufp = state->mem_buf;
        if (state->mem_sizep) *state->mem_sizep = state->mem_len;
    } else {
        result = close(state->descriptor);
    }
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

FILE* open_memstream(char** bufp, size_t* sizep) {
    if (!bufp || !sizep) {
        errno = EINVAL;
        return NULL;
    }
    SiltStream* state = calloc(1U, sizeof(*state));
    char* initial = malloc(64U);
    if (!state || !initial) {
        free(initial);
        free(state);
        errno = ENOMEM;
        return NULL;
    }
    initial[0] = '\0';
    state->descriptor = -1;
    state->ungetc_byte = -1;
    state->dynamic = 1;
    state->is_memstream = 1;
    state->mem_bufp = bufp;
    state->mem_sizep = sizep;
    state->mem_buf = initial;
    state->mem_len = 0;
    state->mem_cap = 64U;
    *bufp = initial;
    *sizep = 0;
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
    SiltStream* state = silt_stream_state(stream);
    int flags = 0;
    if (parse_open_mode(mode, &flags) < 0) {
        errno = EINVAL;
        return NULL;
    }
    if (state->descriptor >= 0) {
        close(state->descriptor);
        state->descriptor = -1;
    }
    silt_reset_stream_buffers(state);
    if (!path) {
        errno = EBADF;
        return NULL;
    }
    int descriptor = open(path, flags, 0666);
    if (descriptor < 0) return NULL;
    state->descriptor = descriptor;
    return stream;
}

int fseeko(FILE* stream, off_t offset, int whence) {
    SiltStream* state = silt_stream_state(stream);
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
    SiltStream* state = silt_stream_state(stream);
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
    (void)silt_stream_state(stream);
    if (mode != _IONBF && mode != _IOLBF && mode != _IOFBF) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}
