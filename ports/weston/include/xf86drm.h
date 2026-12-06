#ifndef SILT_XF86DRM_H
#define SILT_XF86DRM_H

#include <stddef.h>
#include <stdint.h>

static inline char *drmGetFormatModifierName(uint64_t modifier) {
    (void)modifier;
    return NULL;
}

static inline char *drmGetFormatModifierVendor(uint64_t modifier) {
    (void)modifier;
    return NULL;
}

#endif
