#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SILT_STREAM_MAGIC     0x5354524DU
#define SILT_STREAM_WBUF_SIZE 4096U

typedef struct SiltStream {
    FILE opaque;
    uint32_t magic;
    int descriptor;
    int error;
    int eof;
    int ungetc_byte;
    int dynamic;
    int is_memstream;
    int buf_mode; // -1 = auto (isatty -> _IOLBF else _IOFBF), _IONBF, _IOLBF, _IOFBF
    char** mem_bufp;
    size_t* mem_sizep;
    char* mem_buf;
    size_t mem_len;
    size_t mem_cap;
    size_t rpos;
    size_t rlen;
    size_t wlen;
    unsigned char rbuf[4096];
    unsigned char wbuf[SILT_STREAM_WBUF_SIZE];
    struct SiltStream* next;
} SiltStream;

_Static_assert(offsetof(SiltStream, opaque) == 0U,
               "FILE opaque must be the first member of SiltStream");

// stdio_stream.c
SiltStream* silt_stream_state(FILE* stream);
void silt_reset_stream_buffers(SiltStream* state);
int silt_flush_write_buffer(SiltStream* state);
size_t silt_write_raw_fd(SiltStream* state, const unsigned char* data, size_t bytes);
int silt_refill_read_buffer(SiltStream* state);
void silt_stdio_flush_all(void);
