#include "waylandd.h"
#include "xdg-shell-server-protocol.h"

#include <stdlib.h>
#include <string.h>

static void copy_str(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1U < cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void toplevel_destroy_resource(struct wl_resource* resource) {
    WaylanddToplevel* tl = wl_resource_get_user_data(resource);
    if (!tl) return;
    if (tl->xdg_surface) {
        if (tl->xdg_surface->comp->seat.kbd_focus == tl->xdg_surface->surface) {
            waylandd_seat_set_kbd_focus(&tl->xdg_surface->comp->seat, NULL);
        }
        tl->xdg_surface->toplevel = NULL;
        tl->xdg_surface->comp->dirty = 1;
    }
    wl_list_remove(&tl->link);
    free(tl);
}

static void toplevel_destroy(struct wl_client* client,
                             struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void toplevel_set_parent(struct wl_client* client,
                                struct wl_resource* resource,
                                struct wl_resource* parent) {
    (void)client; (void)resource; (void)parent;
}

static void toplevel_set_title(struct wl_client* client,
                               struct wl_resource* resource,
                               const char* title) {
    (void)client;
    WaylanddToplevel* tl = wl_resource_get_user_data(resource);
    copy_str(tl->title, sizeof(tl->title), title);
    tl->xdg_surface->comp->dirty = 1;
}

static void toplevel_set_app_id(struct wl_client* client,
                                struct wl_resource* resource,
                                const char* app_id) {
    (void)client;
    WaylanddToplevel* tl = wl_resource_get_user_data(resource);
    copy_str(tl->app_id, sizeof(tl->app_id), app_id);
}

static void toplevel_show_window_menu(struct wl_client* client,
                                      struct wl_resource* resource,
                                      struct wl_resource* seat,
                                      uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)x; (void)y;
}

static void toplevel_move(struct wl_client* client, struct wl_resource* resource,
                          struct wl_resource* seat, uint32_t serial) {
    (void)client; (void)resource; (void)seat; (void)serial;
}

static void toplevel_resize(struct wl_client* client,
                            struct wl_resource* resource,
                            struct wl_resource* seat,
                            uint32_t serial, uint32_t edges) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)edges;
}

static void toplevel_set_max_size(struct wl_client* client,
                                  struct wl_resource* resource,
                                  int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;
}

static void toplevel_set_min_size(struct wl_client* client,
                                  struct wl_resource* resource,
                                  int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;
}

static void toplevel_set_maximized(struct wl_client* client,
                                   struct wl_resource* resource) {
    (void)client; (void)resource;
}

static void toplevel_unset_maximized(struct wl_client* client,
                                     struct wl_resource* resource) {
    (void)client; (void)resource;
}

static void toplevel_set_fullscreen(struct wl_client* client,
                                    struct wl_resource* resource,
                                    struct wl_resource* output) {
    (void)client; (void)resource; (void)output;
}

static void toplevel_unset_fullscreen(struct wl_client* client,
                                      struct wl_resource* resource) {
    (void)client; (void)resource;
}

static void toplevel_set_minimized(struct wl_client* client,
                                   struct wl_resource* resource) {
    (void)client; (void)resource;
}

static const struct xdg_toplevel_interface g_toplevel_impl = {
    .destroy = toplevel_destroy,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id,
    .show_window_menu = toplevel_show_window_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_max_size,
    .set_min_size = toplevel_set_min_size,
    .set_maximized = toplevel_set_maximized,
    .unset_maximized = toplevel_unset_maximized,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized = toplevel_set_minimized,
};

static void xdg_surface_destroy_resource(struct wl_resource* resource) {
    WaylanddXdgSurface* xs = wl_resource_get_user_data(resource);
    if (!xs) return;
    if (xs->surface) xs->surface->xdg_surface = NULL;
    free(xs);
}

static void xdg_surface_destroy(struct wl_client* client,
                                struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void xdg_surface_get_toplevel(struct wl_client* client,
                                     struct wl_resource* resource,
                                     uint32_t id) {
    WaylanddXdgSurface* xs = wl_resource_get_user_data(resource);
    struct wl_resource* tl_res = wl_resource_create(
        client, &xdg_toplevel_interface,
        wl_resource_get_version(resource), id);
    if (!tl_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    WaylanddToplevel* tl = calloc(1U, sizeof(*tl));
    if (!tl) {
        wl_resource_destroy(tl_res);
        wl_resource_post_no_memory(resource);
        return;
    }
    uint32_t idx = xs->comp->next_window_idx++;
    tl->xdg_surface = xs;
    tl->resource = tl_res;
    tl->x = 40 + (int)(idx % 6U) * 48;
    tl->y = 48 + (int)(idx % 6U) * 36;
    xs->toplevel = tl;
    wl_list_insert(xs->comp->toplevels.prev, &tl->link);
    wl_resource_set_implementation(
        tl_res, &g_toplevel_impl, tl, toplevel_destroy_resource);
}

static void xdg_surface_get_popup(struct wl_client* client,
                                  struct wl_resource* resource,
                                  uint32_t id, struct wl_resource* parent,
                                  struct wl_resource* positioner) {
    (void)client; (void)id; (void)parent; (void)positioner;
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "popups not implemented");
}

static void xdg_surface_set_window_geometry(struct wl_client* client,
                                            struct wl_resource* resource,
                                            int32_t x, int32_t y,
                                            int32_t width, int32_t height) {
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void xdg_surface_ack_configure(struct wl_client* client,
                                      struct wl_resource* resource,
                                      uint32_t serial) {
    (void)client;
    WaylanddXdgSurface* xs = wl_resource_get_user_data(resource);
    if (serial == xs->last_configure_serial) xs->acked = 1;
}

static const struct xdg_surface_interface g_xdg_surface_impl = {
    .destroy = xdg_surface_destroy,
    .get_toplevel = xdg_surface_get_toplevel,
    .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure = xdg_surface_ack_configure,
};

static void positioner_destroy(struct wl_client* client,
                               struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void positioner_set_size(struct wl_client* client,
                                struct wl_resource* resource,
                                int32_t w, int32_t h) {
    (void)client; (void)resource; (void)w; (void)h;
}

static void positioner_set_anchor_rect(struct wl_client* client,
                                       struct wl_resource* resource,
                                       int32_t x, int32_t y,
                                       int32_t w, int32_t h) {
    (void)client; (void)resource; (void)x; (void)y; (void)w; (void)h;
}

static void positioner_set_anchor(struct wl_client* client,
                                  struct wl_resource* resource,
                                  uint32_t anchor) {
    (void)client; (void)resource; (void)anchor;
}

static void positioner_set_gravity(struct wl_client* client,
                                   struct wl_resource* resource,
                                   uint32_t gravity) {
    (void)client; (void)resource; (void)gravity;
}

static void positioner_set_constraint_adjustment(struct wl_client* client,
                                                 struct wl_resource* resource,
                                                 uint32_t adj) {
    (void)client; (void)resource; (void)adj;
}

static void positioner_set_offset(struct wl_client* client,
                                  struct wl_resource* resource,
                                  int32_t x, int32_t y) {
    (void)client; (void)resource; (void)x; (void)y;
}

static const struct xdg_positioner_interface g_positioner_impl = {
    .destroy = positioner_destroy,
    .set_size = positioner_set_size,
    .set_anchor_rect = positioner_set_anchor_rect,
    .set_anchor = positioner_set_anchor,
    .set_gravity = positioner_set_gravity,
    .set_constraint_adjustment = positioner_set_constraint_adjustment,
    .set_offset = positioner_set_offset,
};

static void wm_base_destroy(struct wl_client* client,
                            struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void wm_base_create_positioner(struct wl_client* client,
                                      struct wl_resource* resource,
                                      uint32_t id) {
    struct wl_resource* res = wl_resource_create(
        client, &xdg_positioner_interface,
        wl_resource_get_version(resource), id);
    if (!res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_resource_set_implementation(res, &g_positioner_impl, NULL, NULL);
}

static void wm_base_get_xdg_surface(struct wl_client* client,
                                    struct wl_resource* resource,
                                    uint32_t id,
                                    struct wl_resource* surface_res) {
    WaylanddCompositor* comp = wl_resource_get_user_data(resource);
    WaylanddSurface* surface = wl_resource_get_user_data(surface_res);
    struct wl_resource* xs_res = wl_resource_create(
        client, &xdg_surface_interface,
        wl_resource_get_version(resource), id);
    if (!xs_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    WaylanddXdgSurface* xs = calloc(1U, sizeof(*xs));
    if (!xs) {
        wl_resource_destroy(xs_res);
        wl_resource_post_no_memory(resource);
        return;
    }
    xs->comp = comp;
    xs->surface = surface;
    xs->resource = xs_res;
    surface->xdg_surface = xs;
    wl_resource_set_implementation(
        xs_res, &g_xdg_surface_impl, xs, xdg_surface_destroy_resource);
}

static void wm_base_pong(struct wl_client* client,
                         struct wl_resource* resource, uint32_t serial) {
    (void)client; (void)resource; (void)serial;
}

static const struct xdg_wm_base_interface g_wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

static void bind_wm_base(struct wl_client* client, void* data,
                         uint32_t version, uint32_t id) {
    uint32_t v = version < 2U ? version : 2U;
    struct wl_resource* res = wl_resource_create(
        client, &xdg_wm_base_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &g_wm_base_impl, data, NULL);
}

int waylandd_xdg_shell_init(WaylanddCompositor* comp) {
    if (!wl_global_create(comp->display, &xdg_wm_base_interface, 2,
                          comp, bind_wm_base)) {
        return -1;
    }
    return 0;
}

void waylandd_focus_toplevel(WaylanddCompositor* comp, WaylanddToplevel* tl) {
    if (!comp || !tl || !tl->xdg_surface || !tl->xdg_surface->surface) return;
    wl_list_remove(&tl->link);
    wl_list_insert(comp->toplevels.prev, &tl->link);
    waylandd_seat_set_kbd_focus(&comp->seat, tl->xdg_surface->surface);
    comp->dirty = 1;
}

WaylanddToplevel* waylandd_toplevel_at(WaylanddCompositor* comp,
                                       int32_t x, int32_t y) {
    WaylanddToplevel* tl;
    wl_list_for_each_reverse(tl, &comp->toplevels, link) {
        if (!tl->mapped) continue;
        if (x >= tl->x && x < tl->x + tl->width
            && y >= tl->y && y < tl->y + tl->height) {
            return tl;
        }
    }
    return NULL;
}
