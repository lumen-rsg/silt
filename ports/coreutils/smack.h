#pragma once

#include <errno.h>

static inline int is_smack_enabled(void) { return 0; }
static inline int smack_set_label_for_self(const char* label) {
    (void)label; errno = ENOTSUP; return -1;
}
