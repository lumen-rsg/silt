#pragma once

#include <stdbool.h>
#include <stddef.h>

char* xstrdup(const char* string);

static inline const char* find_in_path(const char* prog) {
    return xstrdup(prog);
}

static inline const char* find_in_given_path(const char* prog, const char* path,
                                             const char* dir, bool optimize_for_exec) {
    (void)path; (void)dir; (void)optimize_for_exec;
    return xstrdup(prog);
}
