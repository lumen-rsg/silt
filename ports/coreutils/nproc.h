#pragma once

enum nproc_query {
    NPROC_ALL,
    NPROC_CURRENT,
    NPROC_CURRENT_OVERRIDABLE,
};

static inline unsigned long num_processors(enum nproc_query query) {
    (void)query;
    return 1UL;
}
