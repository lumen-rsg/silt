#include "waylandd.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static void rect_union_clamped(WaylanddRect* dst, int64_t x0, int64_t y0,
                               int64_t x1, int64_t y1,
                               int64_t max_w, int64_t max_h) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > max_w) x1 = max_w;
    if (y1 > max_h) y1 = max_h;
    if (x0 >= x1 || y0 >= y1) return;

    if (!dst->valid) {
        dst->x0 = (int32_t)x0;
        dst->y0 = (int32_t)y0;
        dst->x1 = (int32_t)x1;
        dst->y1 = (int32_t)y1;
        dst->valid = 1;
    } else {
        if (x0 < dst->x0) dst->x0 = (int32_t)x0;
        if (y0 < dst->y0) dst->y0 = (int32_t)y0;
        if (x1 > dst->x1) dst->x1 = (int32_t)x1;
        if (y1 > dst->y1) dst->y1 = (int32_t)y1;
    }
}

void waylandd_damage_rect(WaylanddCompositor* comp, int32_t x, int32_t y,
                          int32_t w, int32_t h) {
    if (!comp || w <= 0 || h <= 0) return;
    int64_t x0 = (int64_t)x;
    int64_t y0 = (int64_t)y;
    int64_t x1 = x0 + (int64_t)w;
    int64_t y1 = y0 + (int64_t)h;
    rect_union_clamped(&comp->damage, x0, y0, x1, y1,
                       (int64_t)comp->width, (int64_t)comp->height);
    if (comp->damage.valid) {
        comp->dirty = 1;
    }
}

void waylandd_damage_full(WaylanddCompositor* comp) {
    if (!comp) return;
    comp->full_damage = 1;
    comp->damage.x0 = 0;
    comp->damage.y0 = 0;
    comp->damage.x1 = (int32_t)comp->width;
    comp->damage.y1 = (int32_t)comp->height;
    comp->damage.valid = (comp->width > 0 && comp->height > 0);
    comp->dirty = 1;
}

void waylandd_damage_toplevel(WaylanddCompositor* comp,
                              const WaylanddToplevel* tl) {
    if (!comp || !tl || tl->width <= 0 || tl->height <= 0) return;
    int64_t x0 = (int64_t)tl->x - WAYLANDD_BORDER_W;
    int64_t y0 = (int64_t)tl->y - WAYLANDD_TITLEBAR_H - WAYLANDD_BORDER_W;
    int64_t x1 = (int64_t)tl->x + (int64_t)tl->width + WAYLANDD_BORDER_W;
    int64_t y1 = (int64_t)tl->y + (int64_t)tl->height + WAYLANDD_BORDER_W;
    rect_union_clamped(&comp->damage, x0, y0, x1, y1,
                       (int64_t)comp->width, (int64_t)comp->height);
    if (comp->damage.valid) {
        comp->dirty = 1;
    }
}

static void clear_buffer_ref(struct wl_resource** ref,
                             struct wl_listener* listener) {
    if (*ref) {
        wl_list_remove(&listener->link);
        *ref = NULL;
    }
}

static void on_committed_buffer_destroy(struct wl_listener* listener,
                                        void* data) {
    (void)data;
    WaylanddSurface* surface = wl_container_of(
        listener, surface, buffer_destroy_listener);
    surface->buffer_resource = NULL;
}

static void on_pending_buffer_destroy(struct wl_listener* listener,
                                      void* data) {
    (void)data;
    WaylanddSurface* surface = wl_container_of(
        listener, surface, pending_buffer_destroy_listener);
    surface->pending_buffer = NULL;
    surface->has_pending_buffer = 0;
}

static void surface_destroy_resource(struct wl_resource* resource) {
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    wl_resource_set_user_data(resource, NULL);

    WaylanddCompositor* comp = surface->comp;
    WaylanddToplevel* lost_tl = NULL;
    if (surface->xdg_surface) {
        if (surface->xdg_surface->toplevel) {
            lost_tl = surface->xdg_surface->toplevel;
            waylandd_seat_cancel_grab(&comp->seat, lost_tl);
            if (lost_tl->mapped) {
                waylandd_damage_toplevel(comp, lost_tl);
                lost_tl->mapped = 0;
            }
        }
        surface->xdg_surface->surface = NULL;
        surface->xdg_surface = NULL;
    }
    if (comp->seat.kbd_focus == surface) {
        waylandd_seat_set_kbd_focus(&comp->seat, NULL);
        waylandd_focus_topmost_toplevel(comp, lost_tl);
    }
    if (comp->seat.ptr_focus == surface) {
        comp->seat.ptr_focus = NULL;
    }
    clear_buffer_ref(&surface->buffer_resource,
                     &surface->buffer_destroy_listener);
    clear_buffer_ref(&surface->pending_buffer,
                     &surface->pending_buffer_destroy_listener);
    WaylanddFrameCallback* cb;
    WaylanddFrameCallback* tmp;
    wl_list_for_each_safe(cb, tmp, &surface->frame_callbacks, link) {
        wl_list_remove(&cb->link);
        if (cb->resource) {
            wl_resource_set_user_data(cb->resource, NULL);
        }
        free(cb);
    }
    wl_list_for_each_safe(cb, tmp, &surface->pending_frame_callbacks, link) {
        wl_list_remove(&cb->link);
        if (cb->resource) {
            wl_resource_set_user_data(cb->resource, NULL);
        }
        free(cb);
    }
    wl_list_remove(&surface->link);
    free(surface);
}

static void surface_destroy(struct wl_client* client,
                            struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client* client,
                           struct wl_resource* resource,
                           struct wl_resource* buffer,
                           int32_t x, int32_t y) {
    (void)client;
    (void)x;
    (void)y;
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    clear_buffer_ref(&surface->pending_buffer,
                     &surface->pending_buffer_destroy_listener);
    surface->has_pending_buffer = 1;
    if (buffer) {
        surface->pending_buffer = buffer;
        surface->pending_buffer_destroy_listener.notify =
            on_pending_buffer_destroy;
        wl_resource_add_destroy_listener(
            buffer, &surface->pending_buffer_destroy_listener);
    }
}

static void accumulate_surface_damage(WaylanddSurface* surface,
                                      int32_t x, int32_t y,
                                      int32_t width, int32_t height) {
    if (!surface || width <= 0 || height <= 0) return;
    int64_t x0 = (int64_t)x;
    int64_t y0 = (int64_t)y;
    int64_t x1 = x0 + (int64_t)width;
    int64_t y1 = y0 + (int64_t)height;
    rect_union_clamped(&surface->pending_damage, x0, y0, x1, y1,
                       WAYLANDD_MAX_SURFACE_DIM, WAYLANDD_MAX_SURFACE_DIM);
    if (surface->pending_damage.valid) {
        surface->has_pending_damage = 1;
    }
}

static void surface_damage(struct wl_client* client,
                           struct wl_resource* resource,
                           int32_t x, int32_t y,
                           int32_t width, int32_t height) {
    (void)client;
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    accumulate_surface_damage(surface, x, y, width, height);
}

static void frame_callback_destroy(struct wl_resource* resource) {
    WaylanddFrameCallback* cb = wl_resource_get_user_data(resource);
    if (cb) {
        wl_resource_set_user_data(resource, NULL);
        wl_list_remove(&cb->link);
        free(cb);
    }
}

static void surface_frame(struct wl_client* client,
                          struct wl_resource* resource, uint32_t callback) {
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    struct wl_resource* cb_res = wl_resource_create(
        client, &wl_callback_interface, 1, callback);
    if (!cb_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    WaylanddFrameCallback* cb = calloc(1U, sizeof(*cb));
    if (!cb) {
        wl_resource_destroy(cb_res);
        wl_resource_post_no_memory(resource);
        return;
    }
    cb->resource = cb_res;
    wl_list_insert(surface->pending_frame_callbacks.prev, &cb->link);
    wl_resource_set_implementation(cb_res, NULL, cb, frame_callback_destroy);
}

static void surface_set_opaque_region(struct wl_client* client,
                                      struct wl_resource* resource,
                                      struct wl_resource* region) {
    (void)client;
    (void)resource;
    (void)region;
}

static void surface_set_input_region(struct wl_client* client,
                                     struct wl_resource* resource,
                                     struct wl_resource* region) {
    (void)client;
    (void)resource;
    (void)region;
}

static void surface_commit(struct wl_client* client,
                           struct wl_resource* resource) {
    (void)client;
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    WaylanddCompositor* comp = surface->comp;
    int buffer_updated = 0;

    if (surface->has_pending_buffer) {
        buffer_updated = 1;
        if (surface->pending_buffer) {
            struct wl_shm_buffer* check_buf =
                wl_shm_buffer_get(surface->pending_buffer);
            if (check_buf) {
                int32_t bw = wl_shm_buffer_get_width(check_buf);
                int32_t bh = wl_shm_buffer_get_height(check_buf);
                int32_t bstride = wl_shm_buffer_get_stride(check_buf);
                if (bw <= 0 || bh <= 0
                    || bw > WAYLANDD_MAX_SURFACE_DIM
                    || bh > WAYLANDD_MAX_SURFACE_DIM
                    || (int64_t)bstride < (int64_t)bw * 4
                    || (bstride % 4) != 0) {
                    clear_buffer_ref(&surface->pending_buffer,
                                     &surface->pending_buffer_destroy_listener);
                    surface->has_pending_buffer = 0;
                    wl_resource_post_error(
                        resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                        "invalid shm buffer dimensions or stride");
                    return;
                }
            }
        }

        if (surface->buffer_resource
            && surface->buffer_resource != surface->pending_buffer) {
            wl_buffer_send_release(surface->buffer_resource);
        }
        clear_buffer_ref(&surface->buffer_resource,
                         &surface->buffer_destroy_listener);
        if (surface->pending_buffer) {
            surface->buffer_resource = surface->pending_buffer;
            clear_buffer_ref(&surface->pending_buffer,
                             &surface->pending_buffer_destroy_listener);
            surface->buffer_destroy_listener.notify =
                on_committed_buffer_destroy;
            wl_resource_add_destroy_listener(
                surface->buffer_resource, &surface->buffer_destroy_listener);
            struct wl_shm_buffer* shm_buf =
                wl_shm_buffer_get(surface->buffer_resource);
            if (shm_buf) {
                surface->width = wl_shm_buffer_get_width(shm_buf);
                surface->height = wl_shm_buffer_get_height(shm_buf);
            }
        } else {
            surface->width = 0;
            surface->height = 0;
        }
        surface->has_pending_buffer = 0;
    }

    int had_frame_callbacks = !wl_list_empty(&surface->pending_frame_callbacks);
    wl_list_insert_list(surface->frame_callbacks.prev,
                        &surface->pending_frame_callbacks);
    wl_list_init(&surface->pending_frame_callbacks);

    if (surface->xdg_surface) {
        WaylanddXdgSurface* xs = surface->xdg_surface;
        if (!xs->configured) {
            if (xs->toplevel) {
                waylandd_toplevel_send_configure(xs->toplevel, 0, 0, 0);
            } else {
                uint32_t serial = wl_display_next_serial(comp->display);
                xs->last_configure_serial = serial;
                xs->configured = 1;
                wl_resource_post_event(xs->resource, 0U, serial);
            }
        }
        if (xs->toplevel) {
            WaylanddToplevel* tl = xs->toplevel;
            if (surface->buffer_resource && surface->width > 0
                && surface->height > 0) {
                int was_mapped = tl->mapped;
                int size_changed = (tl->width != surface->width
                                    || tl->height != surface->height);
                if (was_mapped && size_changed) {
                    waylandd_damage_toplevel(comp, tl);
                }
                tl->width = surface->width;
                tl->height = surface->height;
                if (!was_mapped) {
                    tl->mapped = 1;
                    waylandd_damage_toplevel(comp, tl);
                    if (comp->seat.kbd_focus == NULL) {
                        waylandd_focus_toplevel(comp, tl);
                    }
                } else if (size_changed) {
                    waylandd_damage_toplevel(comp, tl);
                } else if (surface->has_pending_damage
                           && surface->pending_damage.valid) {
                    int32_t dx0 = surface->pending_damage.x0;
                    int32_t dy0 = surface->pending_damage.y0;
                    int32_t dx1 = surface->pending_damage.x1;
                    int32_t dy1 = surface->pending_damage.y1;
                    if (dx1 > tl->width) dx1 = tl->width;
                    if (dy1 > tl->height) dy1 = tl->height;
                    if (dx0 < dx1 && dy0 < dy1) {
                        waylandd_damage_rect(comp, tl->x + dx0, tl->y + dy0,
                                             dx1 - dx0, dy1 - dy0);
                    }
                } else if (buffer_updated) {
                    waylandd_damage_toplevel(comp, tl);
                }
            } else if (!surface->buffer_resource) {
                if (tl->mapped) {
                    waylandd_seat_cancel_grab(&comp->seat, tl);
                    waylandd_damage_toplevel(comp, tl);
                    tl->mapped = 0;
                    if (comp->seat.kbd_focus == surface) {
                        waylandd_seat_set_kbd_focus(&comp->seat, NULL);
                        waylandd_focus_topmost_toplevel(comp, tl);
                    }
                }
            }
        }
    }

    surface->has_pending_damage = 0;
    surface->pending_damage.valid = 0;

    if (had_frame_callbacks) {
        comp->dirty = 1;
    }
}

static void surface_set_buffer_transform(struct wl_client* client,
                                         struct wl_resource* resource,
                                         int32_t transform) {
    (void)client;
    (void)resource;
    (void)transform;
}

static void surface_set_buffer_scale(struct wl_client* client,
                                     struct wl_resource* resource,
                                     int32_t scale) {
    (void)client;
    (void)resource;
    (void)scale;
}

static void surface_damage_buffer(struct wl_client* client,
                                  struct wl_resource* resource,
                                  int32_t x, int32_t y,
                                  int32_t width, int32_t height) {
    (void)client;
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    accumulate_surface_damage(surface, x, y, width, height);
}

static const struct wl_surface_interface g_surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
};

static void region_destroy(struct wl_client* client,
                           struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void region_add(struct wl_client* client, struct wl_resource* resource,
                       int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    (void)resource;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
}

static void region_subtract(struct wl_client* client,
                            struct wl_resource* resource,
                            int32_t x, int32_t y,
                            int32_t width, int32_t height) {
    (void)client;
    (void)resource;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
}

static const struct wl_region_interface g_region_impl = {
    .destroy = region_destroy,
    .add = region_add,
    .subtract = region_subtract,
};

static void compositor_create_surface(struct wl_client* client,
                                      struct wl_resource* resource,
                                      uint32_t id) {
    WaylanddCompositor* comp = wl_resource_get_user_data(resource);
    struct wl_resource* surf_res = wl_resource_create(
        client, &wl_surface_interface, wl_resource_get_version(resource), id);
    if (!surf_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    WaylanddSurface* surface = calloc(1U, sizeof(*surface));
    if (!surface) {
        wl_resource_destroy(surf_res);
        wl_resource_post_no_memory(resource);
        return;
    }
    surface->comp = comp;
    surface->resource = surf_res;
    wl_list_init(&surface->frame_callbacks);
    wl_list_init(&surface->pending_frame_callbacks);
    wl_list_insert(comp->surfaces.prev, &surface->link);
    wl_resource_set_implementation(
        surf_res, &g_surface_impl, surface, surface_destroy_resource);
}

static void compositor_create_region(struct wl_client* client,
                                     struct wl_resource* resource,
                                     uint32_t id) {
    struct wl_resource* reg_res = wl_resource_create(
        client, &wl_region_interface, wl_resource_get_version(resource), id);
    if (!reg_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_resource_set_implementation(reg_res, &g_region_impl, NULL, NULL);
}

static const struct wl_compositor_interface g_compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

static void bind_compositor(struct wl_client* client, void* data,
                            uint32_t version, uint32_t id) {
    uint32_t v = version < 4U ? version : 4U;
    struct wl_resource* res = wl_resource_create(
        client, &wl_compositor_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &g_compositor_impl, data, NULL);
}

static void output_release(struct wl_client* client,
                           struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_output_interface g_output_impl = {
    .release = output_release,
};

static void bind_output(struct wl_client* client, void* data,
                        uint32_t version, uint32_t id) {
    WaylanddCompositor* comp = (WaylanddCompositor*)data;
    uint32_t v = version < 3U ? version : 3U;
    struct wl_resource* res = wl_resource_create(
        client, &wl_output_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &g_output_impl, comp, NULL);
    wl_output_send_geometry(
        res, 0, 0, (int32_t)comp->width / 4, (int32_t)comp->height / 4,
        WL_OUTPUT_SUBPIXEL_UNKNOWN, "Silt", "VirtioGPU",
        WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(
        res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        (int32_t)comp->width, (int32_t)comp->height, 60000);
    if (v >= 2U) wl_output_send_scale(res, 1);
    if (v >= 2U) wl_output_send_done(res);
}

int waylandd_compositor_init(WaylanddCompositor* comp) {
    wl_list_init(&comp->surfaces);
    wl_list_init(&comp->toplevels);
    wl_list_init(&comp->output_resources);
    if (!wl_global_create(comp->display, &wl_compositor_interface, 4,
                          comp, bind_compositor)) {
        return -1;
    }
    if (!wl_global_create(comp->display, &wl_output_interface, 3,
                          comp, bind_output)) {
        return -1;
    }
    waylandd_damage_full(comp);
    return 0;
}

static void fill_rect_clipped(uint32_t* pixels, uint32_t pitch,
                              const WaylanddRect* clip,
                              int64_t x, int64_t y, int64_t w, int64_t h,
                              uint32_t color) {
    if (w <= 0 || h <= 0) return;
    int64_t x0 = x > clip->x0 ? x : clip->x0;
    int64_t y0 = y > clip->y0 ? y : clip->y0;
    int64_t x1 = (x + w) < clip->x1 ? (x + w) : clip->x1;
    int64_t y1 = (y + h) < clip->y1 ? (y + h) : clip->y1;
    if (x0 >= x1 || y0 >= y1) return;

    for (int64_t py = y0; py < y1; py++) {
        uint32_t* row = pixels + (size_t)py * (size_t)pitch;
        for (int64_t px = x0; px < x1; px++) {
            row[px] = color;
        }
    }
}

static inline uint32_t mul_div255(uint32_t c, uint32_t a) {
    uint32_t x = c * a + 128U;
    return (x + (x >> 8)) >> 8;
}

static inline uint32_t blend_premul_argb(uint32_t dst, uint32_t src) {
    uint32_t a = src >> 24;
    if (a == 255U) return src;
    if (src == 0U) return dst;
    uint32_t inv = 255U - a;
    uint32_t r = ((src >> 16) & 0xFFU) + mul_div255((dst >> 16) & 0xFFU, inv);
    uint32_t g = ((src >> 8) & 0xFFU) + mul_div255((dst >> 8) & 0xFFU, inv);
    uint32_t b = (src & 0xFFU) + mul_div255(dst & 0xFFU, inv);
    if (r > 255U) r = 255U;
    if (g > 255U) g = 255U;
    if (b > 255U) b = 255U;
    return 0xFF000000U | (r << 16) | (g << 8) | b;
}

static void draw_close_button(uint32_t* pixels, uint32_t pitch,
                              const WaylanddRect* clip,
                              const WaylanddToplevel* tl, int focused) {
    if (tl->width < WAYLANDD_CLOSE_BTN_W + 4) return;
    int64_t bx = (int64_t)tl->x + (int64_t)tl->width - WAYLANDD_CLOSE_BTN_W - 2;
    int64_t by = (int64_t)tl->y - WAYLANDD_TITLEBAR_H + 3;
    int64_t bw = WAYLANDD_CLOSE_BTN_W;
    int64_t bh = WAYLANDD_TITLEBAR_H - 6;
    uint32_t btn_col = focused ? 0xFFC04848U : 0xFF603838U;
    fill_rect_clipped(pixels, pitch, clip, bx, by, bw, bh, btn_col);

    // Draw an 'X' glyph inside the close button.
    int64_t cx0 = bx + 5;
    int64_t cy0 = by + 4;
    for (int64_t i = 0; i < 10; i++) {
        int64_t px1 = cx0 + i;
        int64_t px2 = cx0 + 9 - i;
        int64_t py = cy0 + i;
        if (py >= clip->y0 && py < clip->y1) {
            if (px1 >= clip->x0 && px1 < clip->x1) {
                pixels[(size_t)py * (size_t)pitch + (size_t)px1] = 0xFFFFFFFFU;
            }
            if (px2 >= clip->x0 && px2 < clip->x1) {
                pixels[(size_t)py * (size_t)pitch + (size_t)px2] = 0xFFFFFFFFU;
            }
        }
    }
}

static void draw_cursor(uint32_t* pixels, uint32_t pitch,
                        const WaylanddRect* clip, int32_t cx, int32_t cy) {
    static const uint8_t arrow[8] = {
        0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xE0, 0xB0, 0x18,
    };
    for (int dy = 0; dy < 8; dy++) {
        int64_t py = (int64_t)cy + dy;
        if (py < clip->y0 || py >= clip->y1) continue;
        for (int dx = 0; dx < 8; dx++) {
            int64_t px = (int64_t)cx + dx;
            if (px < clip->x0 || px >= clip->x1) continue;
            if ((arrow[dy] & (0x80U >> dx)) != 0) {
                pixels[(size_t)py * (size_t)pitch + (size_t)px] = 0xFFFFFFFFU;
            }
        }
    }
}

void waylandd_repaint(WaylanddCompositor* comp) {
    if (!comp->dirty) return;
    comp->dirty = 0;

    WaylanddRect clip = {0};
    if (comp->full_damage) {
        clip.x0 = 0;
        clip.y0 = 0;
        clip.x1 = (int32_t)comp->width;
        clip.y1 = (int32_t)comp->height;
        clip.valid = (comp->width > 0 && comp->height > 0);
    } else {
        clip = comp->damage;
    }
    comp->full_damage = 0;
    comp->damage.valid = 0;

    if (clip.valid && clip.x0 < clip.x1 && clip.y0 < clip.y1) {
        if (!comp->fb_pixels) {
            comp->fb_pixels = calloc(comp->fb_bytes, 1U);
            if (!comp->fb_pixels) goto send_callbacks;
        }
        if (comp->is_virtio_gpu && !comp->shadow_pixels && comp->fb_bytes > 0) {
            comp->shadow_pixels = calloc(comp->fb_bytes, 1U);
            if (comp->shadow_pixels) {
                clip.x0 = 0;
                clip.y0 = 0;
                clip.x1 = (int32_t)comp->width;
                clip.y1 = (int32_t)comp->height;
            }
        }

        uint32_t* target = comp->shadow_pixels ? comp->shadow_pixels
                                               : comp->fb_pixels;
        uint32_t dst_pitch = comp->stride / 4U;

        fill_rect_clipped(target, dst_pitch, &clip,
                          0, 0, (int64_t)comp->width, (int64_t)comp->height,
                          0xFF182028U);

        WaylanddToplevel* tl;
        wl_list_for_each(tl, &comp->toplevels, link) {
            if (!tl->mapped || !tl->xdg_surface || !tl->xdg_surface->surface) {
                continue;
            }
            WaylanddSurface* surf = tl->xdg_surface->surface;
            if (!surf->buffer_resource) continue;
            struct wl_shm_buffer* shm_buf =
                wl_shm_buffer_get(surf->buffer_resource);
            if (!shm_buf) continue;

            int64_t frame_x0 = (int64_t)tl->x - WAYLANDD_BORDER_W;
            int64_t frame_y0 = (int64_t)tl->y - WAYLANDD_TITLEBAR_H
                               - WAYLANDD_BORDER_W;
            int64_t frame_w = (int64_t)tl->width + 2 * WAYLANDD_BORDER_W;
            int64_t frame_h = (int64_t)tl->height + WAYLANDD_TITLEBAR_H
                              + 2 * WAYLANDD_BORDER_W;
            if (frame_x0 >= clip.x1 || frame_y0 >= clip.y1
                || frame_x0 + frame_w <= clip.x0
                || frame_y0 + frame_h <= clip.y0) {
                continue;
            }

            int focused = (comp->seat.kbd_focus == surf);
            uint32_t border_col = focused ? 0xFF5882B4U : 0xFF384454U;
            uint32_t title_col = focused ? 0xFF2E3B4EU : 0xFF222A35U;
            fill_rect_clipped(target, dst_pitch, &clip,
                              frame_x0, frame_y0, frame_w, frame_h,
                              border_col);
            fill_rect_clipped(target, dst_pitch, &clip,
                              (int64_t)tl->x,
                              (int64_t)tl->y - WAYLANDD_TITLEBAR_H,
                              (int64_t)tl->width, WAYLANDD_TITLEBAR_H,
                              title_col);
            draw_close_button(target, dst_pitch, &clip, tl, focused);

            wl_shm_buffer_begin_access(shm_buf);
            const uint8_t* src_base = wl_shm_buffer_get_data(shm_buf);
            int32_t src_stride = wl_shm_buffer_get_stride(shm_buf);
            uint32_t fmt = wl_shm_buffer_get_format(shm_buf);
            int32_t bw = wl_shm_buffer_get_width(shm_buf);
            int32_t bh = wl_shm_buffer_get_height(shm_buf);

            if (src_base && bw > 0 && bh > 0
                && bw <= WAYLANDD_MAX_SURFACE_DIM
                && bh <= WAYLANDD_MAX_SURFACE_DIM
                && (int64_t)src_stride >= (int64_t)bw * 4
                && (src_stride % 4) == 0) {
                int64_t dst_x0 = (int64_t)tl->x;
                int64_t dst_y0 = (int64_t)tl->y;
                int64_t vis_x0 = dst_x0 > clip.x0 ? dst_x0 : clip.x0;
                int64_t vis_y0 = dst_y0 > clip.y0 ? dst_y0 : clip.y0;
                int64_t vis_x1 = (dst_x0 + bw) < clip.x1
                                     ? (dst_x0 + bw) : clip.x1;
                int64_t vis_y1 = (dst_y0 + bh) < clip.y1
                                     ? (dst_y0 + bh) : clip.y1;

                if (vis_x0 < vis_x1 && vis_y0 < vis_y1) {
                    int32_t sx_start = (int32_t)(vis_x0 - dst_x0);
                    int32_t sx_count = (int32_t)(vis_x1 - vis_x0);
                    int32_t sy_start = (int32_t)(vis_y0 - dst_y0);
                    int32_t sy_end = (int32_t)(vis_y1 - dst_y0);

                    if (fmt == WL_SHM_FORMAT_XRGB8888) {
                        size_t row_bytes = (size_t)sx_count * sizeof(uint32_t);
                        for (int32_t sy = sy_start; sy < sy_end; sy++) {
                            size_t dy = (size_t)(dst_y0 + sy);
                            const uint32_t* srow = (const uint32_t*)(
                                src_base + (size_t)sy * (size_t)src_stride);
                            uint32_t* drow = target + dy * (size_t)dst_pitch
                                             + (size_t)vis_x0;
                            memcpy(drow, srow + (size_t)sx_start, row_bytes);
                        }
                    } else if (fmt == WL_SHM_FORMAT_ARGB8888) {
                        for (int32_t sy = sy_start; sy < sy_end; sy++) {
                            size_t dy = (size_t)(dst_y0 + sy);
                            const uint32_t* srow = (const uint32_t*)(
                                src_base + (size_t)sy * (size_t)src_stride);
                            uint32_t* drow = target + dy * (size_t)dst_pitch
                                             + (size_t)vis_x0;
                            const uint32_t* sp = srow + (size_t)sx_start;
                            for (int32_t i = 0; i < sx_count; i++) {
                                drow[i] = blend_premul_argb(drow[i], sp[i]);
                            }
                        }
                    } else {
                        for (int32_t sy = sy_start; sy < sy_end; sy++) {
                            size_t dy = (size_t)(dst_y0 + sy);
                            const uint32_t* srow = (const uint32_t*)(
                                src_base + (size_t)sy * (size_t)src_stride);
                            uint32_t* drow = target + dy * (size_t)dst_pitch
                                             + (size_t)vis_x0;
                            const uint32_t* sp = srow + (size_t)sx_start;
                            for (int32_t i = 0; i < sx_count; i++) {
                                drow[i] = sp[i] | 0xFF000000U;
                            }
                        }
                    }
                }
            }
            wl_shm_buffer_end_access(shm_buf);
        }

        if (comp->input_count > 0) {
            draw_cursor(target, dst_pitch, &clip,
                        comp->seat.ptr_x, comp->seat.ptr_y);
        }

        if (target == comp->shadow_pixels && comp->fb_pixels) {
            size_t copy_bytes =
                (size_t)(clip.x1 - clip.x0) * sizeof(uint32_t);
            for (int32_t py = clip.y0; py < clip.y1; py++) {
                size_t off = (size_t)py * (size_t)dst_pitch + (size_t)clip.x0;
                memcpy(comp->fb_pixels + off, comp->shadow_pixels + off,
                       copy_bytes);
            }
        }

        waylandd_backend_flush(
            comp, (uint32_t)clip.x0, (uint32_t)clip.y0,
            (uint32_t)(clip.x1 - clip.x0), (uint32_t)(clip.y1 - clip.y0));
    }

send_callbacks:
    ;
    uint32_t now_ms = waylandd_backend_uptime_ms(comp);
    WaylanddSurface* surf;
    wl_list_for_each(surf, &comp->surfaces, link) {
        WaylanddFrameCallback* cb;
        WaylanddFrameCallback* tmp;
        wl_list_for_each_safe(cb, tmp, &surf->frame_callbacks, link) {
            wl_callback_send_done(cb->resource, now_ms);
            wl_resource_destroy(cb->resource);
        }
    }
}
