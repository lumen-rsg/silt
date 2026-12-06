#ifndef SILT_LIBINPUT_STUB_H
#define SILT_LIBINPUT_STUB_H

#include <stdint.h>

struct libinput_device;

enum libinput_config_status {
    LIBINPUT_CONFIG_STATUS_SUCCESS = 0,
    LIBINPUT_CONFIG_STATUS_UNSUPPORTED,
    LIBINPUT_CONFIG_STATUS_INVALID,
};

enum libinput_config_accel_profile {
    LIBINPUT_CONFIG_ACCEL_PROFILE_NONE = 0,
    LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT = (1 << 0),
    LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE = (1 << 1),
};

enum libinput_config_scroll_method {
    LIBINPUT_CONFIG_SCROLL_NO_SCROLL = 0,
    LIBINPUT_CONFIG_SCROLL_2FG = (1 << 0),
    LIBINPUT_CONFIG_SCROLL_EDGE = (1 << 1),
    LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN = (1 << 2),
};

static inline const char *libinput_device_get_name(struct libinput_device *d) {
    (void)d;
    return "";
}
static inline int libinput_device_config_tap_get_finger_count(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_tap_set_enabled(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline enum libinput_config_status libinput_device_config_tap_set_drag_enabled(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline enum libinput_config_status libinput_device_config_tap_set_drag_lock_enabled(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline int libinput_device_config_dwt_is_available(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_dwt_set_enabled(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline int libinput_device_config_middle_emulation_is_available(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_middle_emulation_set_enabled(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline int libinput_device_config_left_handed_is_available(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_left_handed_set(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline int libinput_device_config_rotation_is_available(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_rotation_set_angle(struct libinput_device *d, unsigned int a) {
    (void)d; (void)a;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline int libinput_device_config_accel_is_available(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline uint32_t libinput_device_config_accel_get_profiles(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_accel_set_profile(struct libinput_device *d, enum libinput_config_accel_profile p) {
    (void)d; (void)p;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline enum libinput_config_status libinput_device_config_accel_set_speed(struct libinput_device *d, double s) {
    (void)d; (void)s;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline int libinput_device_config_scroll_has_natural_scroll(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_scroll_set_natural_scroll_enabled(struct libinput_device *d, int e) {
    (void)d; (void)e;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline uint32_t libinput_device_config_scroll_get_methods(struct libinput_device *d) {
    (void)d;
    return 0;
}
static inline enum libinput_config_status libinput_device_config_scroll_set_method(struct libinput_device *d, enum libinput_config_scroll_method m) {
    (void)d; (void)m;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}
static inline enum libinput_config_status libinput_device_config_scroll_set_button(struct libinput_device *d, uint32_t b) {
    (void)d; (void)b;
    return LIBINPUT_CONFIG_STATUS_SUCCESS;
}

#endif
