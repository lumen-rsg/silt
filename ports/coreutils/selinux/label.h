#pragma once

struct selabel_handle;
#define SELABEL_CTX_FILE 0

static inline struct selabel_handle* selabel_open(int backend, const void* opts, unsigned nopts) {
    (void)backend; (void)opts; (void)nopts;
    return NULL;
}
