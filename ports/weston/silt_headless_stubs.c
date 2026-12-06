#include "config.h"

#include <libweston/libweston.h>
#include "shared/cairo-util.h"
#include "gl-borders.h"

struct theme *theme_create(void) {
    return NULL;
}

void theme_destroy(struct theme *t) {
    (void)t;
}

struct frame *frame_create(struct theme *t, int32_t width, int32_t height,
                           uint32_t buttons, const char *title,
                           cairo_surface_t *icon) {
    (void)t; (void)width; (void)height;
    (void)buttons; (void)title; (void)icon;
    return NULL;
}

void frame_destroy(struct frame *frame) {
    (void)frame;
}

void frame_resize_inside(struct frame *frame, int32_t width, int32_t height) {
    (void)frame; (void)width; (void)height;
}

int frame_width(struct frame *frame) {
    (void)frame;
    return 0;
}

int frame_height(struct frame *frame) {
    (void)frame;
    return 0;
}

void frame_interior(struct frame *frame, int32_t *x, int32_t *y,
                    int32_t *width, int32_t *height) {
    (void)frame;
    if (x) *x = 0;
    if (y) *y = 0;
    if (width) *width = 0;
    if (height) *height = 0;
}

uint32_t frame_status(struct frame *frame) {
    (void)frame;
    return 0;
}

void weston_gl_borders_update(struct weston_gl_borders *borders,
                              struct frame *frame,
                              struct weston_output *output) {
    (void)borders; (void)frame; (void)output;
}

void weston_gl_borders_fini(struct weston_gl_borders *borders,
                            struct weston_output *output) {
    (void)borders; (void)output;
}
