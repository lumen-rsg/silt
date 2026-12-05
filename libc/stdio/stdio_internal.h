#pragma once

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
    int is_memstream;
    char** mem_bufp;
    size_t* mem_sizep;
    char* mem_buf;
    size_t mem_len;
    size_t mem_cap;
    size_t rpos;
    size_t rlen;
    unsigned char rbuf[4096];
    struct SiltStream* next;
} SiltStream;

// stdio_stream.c
SiltStream* silt_stream_state(FILE* stream);
void silt_reset_stream_buffers(SiltStream* state);
int silt_refill_read_buffer(SiltStream* state);
