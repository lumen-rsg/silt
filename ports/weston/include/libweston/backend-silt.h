#ifndef WESTON_COMPOSITOR_SILT_H
#define WESTON_COMPOSITOR_SILT_H

#include <libweston/libweston.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WESTON_SILT_BACKEND_CONFIG_VERSION 1

struct weston_silt_backend_config {
    struct weston_backend_config base;
};

#ifdef __cplusplus
}
#endif

#endif
