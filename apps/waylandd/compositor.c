#include "waylandd.h"

#include <stdlib.h>
#include <string.h>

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
    if (surface->comp->seat.kbd_focus == surface) {
        waylandd_seat_set_kbd_focus(&surface->comp->seat, NULL);
    }
    if (surface->comp->seat.ptr_focus == surface) {
        surface->comp->seat.ptr_focus = NULL;
    }
    clear_buffer_ref(&surface->buffer_resource,
                     &surface->buffer_destroy_listener);
    clear_buffer_ref(&surface->pending_buffer,
                     &surface->pending_buffer_destroy_listener);
    WaylanddFrameCallback* cb;
    WaylanddFrameCallback* tmp;
    wl_list_for_each_safe(cb, tmp, &surface->frame_callbacks, link) {
        wl_list_remove(&cb->link);
        free(cb);
    }
    wl_list_for_each_safe(cb, tmp, &surface->pending_frame_callbacks, link) {
        wl_list_remove(&cb->link);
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

static void surface_damage(struct wl_client* client,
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

static void frame_callback_destroy(struct wl_resource* resource) {
    WaylanddFrameCallback* cb = wl_resource_get_user_data(resource);
    if (cb) {
        wl_list_remove(&cb->link);
        free(cb);
    }
}

static void surface_frame(struct wl_client* client,
                          struct wl_resource* resource, uint32_t callback) {
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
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
    if (surface->has_pending_buffer) {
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

    wl_list_insert_list(surface->frame_callbacks.prev,
                        &surface->pending_frame_callbacks);
    wl_list_init(&surface->pending_frame_callbacks);

    if (surface->xdg_surface) {
        WaylanddXdgSurface* xs = surface->xdg_surface;
        if (!xs->configured) {
            uint32_t serial = wl_display_next_serial(surface->comp->display);
            xs->last_configure_serial = serial;
            xs->configured = 1;
            if (xs->toplevel) {
                struct wl_array states;
                wl_array_init(&states);
                if (surface->comp->seat.kbd_focus == surface
                    || surface->comp->seat.kbd_focus == NULL) {
                    uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
                    if (s) *s = 4U; // XDG_TOPLEVEL_STATE_ACTIVATED
                }
                wl_resource_post_event(
                    xs->toplevel->resource, 0U, 0, 0, &states);
                wl_array_release(&states);
            }
            wl_resource_post_event(xs->resource, 0U, serial);
        }
        if (xs->toplevel) {
            if (surface->buffer_resource && surface->width > 0
                && surface->height > 0) {
                xs->toplevel->width = surface->width;
                xs->toplevel->height = surface->height;
                if (!xs->toplevel->mapped) {
                    xs->toplevel->mapped = 1;
                    waylandd_focus_toplevel(surface->comp, xs->toplevel);
                }
            } else if (!surface->buffer_resource) {
                xs->toplevel->mapped = 0;
            }
        }
    }
    surface->comp->dirty = 1;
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
    (void)resource;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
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
    return 0;
}

static void fill_rect(WaylanddCompositor* comp, int x, int y, int w, int h,
                      uint32_t color) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > (int)comp->width ? (int)comp->width : x + w;
    int y1 = y + h > (int)comp->height ? (int)comp->height : y + h;
    uint32_t pitch = comp->stride / 4U;
    for (int py = y0; py < y1; py++) {
        uint32_t* row = comp->fb_pixels + (uint32_t)py * pitch;
        for (int px = x0; px < x1; px++) {
            row[px] = color;
        }
    }
}

static uint32_t blend_argb(uint32_t dst, uint32_t src) {
    uint32_t a = src >> 24;
    if (a == 255U) return src;
    if (a == 0U) return dst;
    uint32_t inv = 255U - a;
    uint32_t r = (((src >> 16) & 0xFFU) * a + ((dst >> 16) & 0xFFU) * inv) / 255U;
    uint32_t g = (((src >> 8) & 0xFFU) * a + ((dst >> 8) & 0xFFU) * inv) / 255U;
    uint32_t b = ((src & 0xFFU) * a + (dst & 0xFFU) * inv) / 255U;
    return 0xFF000000U | (r << 16) | (g << 8) | b;
}

static void draw_cursor(WaylanddCompositor* comp, int32_t cx, int32_t cy) {
    static const uint8_t arrow[8] = {
        0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xE0, 0xB0, 0x18,
    };
    uint32_t pitch = comp->stride / 4U;
    for (int dy = 0; dy < 8; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= (int)comp->height) continue;
        for (int dx = 0; dx < 8; dx++) {
            int px = cx + dx;
            if (px < 0 || px >= (int)comp->width) continue;
            if ((arrow[dy] & (0x80U >> dx)) != 0) {
                comp->fb_pixels[(uint32_t)py * pitch + (uint32_t)px] = 0xFFFFFFFFU;
            }
        }
    }
}

void waylandd_repaint(WaylanddCompositor* comp) {
    if (!comp->dirty) return;
    comp->dirty = 0;

    if (!comp->fb_pixels) {
        comp->fb_pixels = calloc(comp->fb_bytes, 1U);
        if (!comp->fb_pixels) return;
    }

    fill_rect(comp, 0, 0, (int)comp->width, (int)comp->height, 0xFF182028U);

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

        int focused = (comp->seat.kbd_focus == surf);
        uint32_t border_col = focused ? 0xFF5882B4U : 0xFF384454U;
        uint32_t title_col = focused ? 0xFF2E3B4EU : 0xFF222A35U;
        fill_rect(comp,
                  tl->x - WAYLANDD_BORDER_W,
                  tl->y - WAYLANDD_TITLEBAR_H - WAYLANDD_BORDER_W,
                  tl->width + 2 * WAYLANDD_BORDER_W,
                  tl->height + WAYLANDD_TITLEBAR_H + 2 * WAYLANDD_BORDER_W,
                  border_col);
        fill_rect(comp, tl->x, tl->y - WAYLANDD_TITLEBAR_H,
                  tl->width, WAYLANDD_TITLEBAR_H, title_col);

        wl_shm_buffer_begin_access(shm_buf);
        const uint8_t* src_base = wl_shm_buffer_get_data(shm_buf);
        int32_t src_stride = wl_shm_buffer_get_stride(shm_buf);
        uint32_t fmt = wl_shm_buffer_get_format(shm_buf);
        int bw = wl_shm_buffer_get_width(shm_buf);
        int bh = wl_shm_buffer_get_height(shm_buf);
        uint32_t dst_pitch = comp->stride / 4U;

        for (int sy = 0; sy < bh; sy++) {
            int dy = tl->y + sy;
            if (dy < 0 || dy >= (int)comp->height) continue;
            const uint32_t* srow =
                (const uint32_t*)(src_base + (size_t)sy * (size_t)src_stride);
            uint32_t* drow = comp->fb_pixels + (uint32_t)dy * dst_pitch;
            for (int sx = 0; sx < bw; sx++) {
                int dx = tl->x + sx;
                if (dx < 0 || dx >= (int)comp->width) continue;
                uint32_t px = srow[sx];
                if (fmt == WL_SHM_FORMAT_ARGB8888) {
                    drow[dx] = blend_argb(drow[dx], px);
                } else {
                    drow[dx] = px | 0xFF000000U;
                }
            }
        }
        wl_shm_buffer_end_access(shm_buf);
    }

    if (comp->input_count > 0) {
        draw_cursor(comp, comp->seat.ptr_x, comp->seat.ptr_y);
    }

    waylandd_backend_flush(comp, 0, 0, comp->width, comp->height);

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
