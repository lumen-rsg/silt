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

static inline int64_t rect_area(const WaylanddRect* r) {
    if (!r->valid || r->x1 <= r->x0 || r->y1 <= r->y0) return 0;
    return (int64_t)(r->x1 - r->x0) * (int64_t)(r->y1 - r->y0);
}

static inline int rects_overlap_or_touch(const WaylanddRect* a,
                                         const WaylanddRect* b) {
    return !(a->x1 < b->x0 || b->x1 < a->x0 || a->y1 < b->y0 || b->y1 < a->y0);
}

static inline int rect_contains(const WaylanddRect* outer,
                                const WaylanddRect* inner) {
    return outer->x0 <= inner->x0 && outer->y0 <= inner->y0
        && outer->x1 >= inner->x1 && outer->y1 >= inner->y1;
}

static void region_clear(WaylanddRegion* reg) {
    reg->count = 0;
}

static void region_add_rect(WaylanddRegion* reg, int max_rects,
                            int64_t x0, int64_t y0, int64_t x1, int64_t y1,
                            int64_t max_w, int64_t max_h) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > max_w) x1 = max_w;
    if (y1 > max_h) y1 = max_h;
    if (x0 >= x1 || y0 >= y1) return;

    WaylanddRect nr = {
        .x0 = (int32_t)x0,
        .y0 = (int32_t)y0,
        .x1 = (int32_t)x1,
        .y1 = (int32_t)y1,
        .valid = 1,
    };

    for (int i = 0; i < reg->count; i++) {
        if (rect_contains(&reg->rects[i], &nr)) {
            return;
        }
        if (rect_contains(&nr, &reg->rects[i])) {
            reg->rects[i] = reg->rects[reg->count - 1];
            reg->count--;
            i--;
            continue;
        }
        // Merge overlapping/touching rects only if union adds minimal overhead
        // (or if identical horizontal/vertical strip).
        if (rects_overlap_or_touch(&reg->rects[i], &nr)) {
            WaylanddRect u = reg->rects[i];
            if (nr.x0 < u.x0) u.x0 = nr.x0;
            if (nr.y0 < u.y0) u.y0 = nr.y0;
            if (nr.x1 > u.x1) u.x1 = nr.x1;
            if (nr.y1 > u.y1) u.y1 = nr.y1;
            int64_t u_area = rect_area(&u);
            int64_t sum_area = rect_area(&reg->rects[i]) + rect_area(&nr);
            if (u_area <= sum_area + (sum_area >> 2)) {
                reg->rects[i] = reg->rects[reg->count - 1];
                reg->count--;
                nr = u;
                i = -1;
            }
        }
    }

    if (reg->count < max_rects) {
        reg->rects[reg->count++] = nr;
        return;
    }

    // Merge the pair (including nr) with minimum wasted bounding-box area.
    int best_a = -1;
    int best_b = -1;
    int64_t best_waste = INT64_MAX;
    for (int i = 0; i < reg->count; i++) {
        WaylanddRect u = reg->rects[i];
        if (nr.x0 < u.x0) u.x0 = nr.x0;
        if (nr.y0 < u.y0) u.y0 = nr.y0;
        if (nr.x1 > u.x1) u.x1 = nr.x1;
        if (nr.y1 > u.y1) u.y1 = nr.y1;
        int64_t waste = rect_area(&u) - rect_area(&reg->rects[i]) - rect_area(&nr);
        if (waste < best_waste) {
            best_waste = waste;
            best_a = i;
            best_b = -1;
        }
        for (int j = i + 1; j < reg->count; j++) {
            WaylanddRect v = reg->rects[i];
            if (reg->rects[j].x0 < v.x0) v.x0 = reg->rects[j].x0;
            if (reg->rects[j].y0 < v.y0) v.y0 = reg->rects[j].y0;
            if (reg->rects[j].x1 > v.x1) v.x1 = reg->rects[j].x1;
            if (reg->rects[j].y1 > v.y1) v.y1 = reg->rects[j].y1;
            int64_t vw = rect_area(&v) - rect_area(&reg->rects[i])
                         - rect_area(&reg->rects[j]);
            if (vw < best_waste) {
                best_waste = vw;
                best_a = i;
                best_b = j;
            }
        }
    }
    if (best_a >= 0) {
        if (best_b < 0) {
            if (nr.x0 < reg->rects[best_a].x0) reg->rects[best_a].x0 = nr.x0;
            if (nr.y0 < reg->rects[best_a].y0) reg->rects[best_a].y0 = nr.y0;
            if (nr.x1 > reg->rects[best_a].x1) reg->rects[best_a].x1 = nr.x1;
            if (nr.y1 > reg->rects[best_a].y1) reg->rects[best_a].y1 = nr.y1;
        } else {
            if (reg->rects[best_b].x0 < reg->rects[best_a].x0) {
                reg->rects[best_a].x0 = reg->rects[best_b].x0;
            }
            if (reg->rects[best_b].y0 < reg->rects[best_a].y0) {
                reg->rects[best_a].y0 = reg->rects[best_b].y0;
            }
            if (reg->rects[best_b].x1 > reg->rects[best_a].x1) {
                reg->rects[best_a].x1 = reg->rects[best_b].x1;
            }
            if (reg->rects[best_b].y1 > reg->rects[best_a].y1) {
                reg->rects[best_a].y1 = reg->rects[best_b].y1;
            }
            reg->rects[best_b] = nr;
        }
    }
}

static void region_subtract_rect(WaylanddRegion* reg, const WaylanddRect* sub) {
    if (!sub->valid || sub->x0 >= sub->x1 || sub->y0 >= sub->y1) return;
    WaylanddRegion out;
    out.count = 0;

    for (int i = 0; i < reg->count; i++) {
        WaylanddRect r = reg->rects[i];
        int32_t ix0 = r.x0 > sub->x0 ? r.x0 : sub->x0;
        int32_t iy0 = r.y0 > sub->y0 ? r.y0 : sub->y0;
        int32_t ix1 = r.x1 < sub->x1 ? r.x1 : sub->x1;
        int32_t iy1 = r.y1 < sub->y1 ? r.y1 : sub->y1;
        if (ix0 >= ix1 || iy0 >= iy1) {
            if (out.count < WAYLANDD_REGION_MAX_RECTS) {
                out.rects[out.count++] = r;
            }
            continue;
        }
        WaylanddRect pieces[4];
        int pcount = 0;
        if (r.y0 < iy0) {
            pieces[pcount++] = (WaylanddRect){ r.x0, r.y0, r.x1, iy0, 1 };
        }
        if (iy1 < r.y1) {
            pieces[pcount++] = (WaylanddRect){ r.x0, iy1, r.x1, r.y1, 1 };
        }
        if (r.x0 < ix0) {
            pieces[pcount++] = (WaylanddRect){ r.x0, iy0, ix0, iy1, 1 };
        }
        if (ix1 < r.x1) {
            pieces[pcount++] = (WaylanddRect){ ix1, iy0, r.x1, iy1, 1 };
        }
        if (out.count + pcount <= WAYLANDD_REGION_MAX_RECTS) {
            for (int p = 0; p < pcount; p++) {
                out.rects[out.count++] = pieces[p];
            }
        } else if (out.count < WAYLANDD_REGION_MAX_RECTS) {
            // Conservatively retain unsplit rect when fragment cap is hit.
            out.rects[out.count++] = r;
        }
    }
    *reg = out;
}

void waylandd_damage_rect64(WaylanddCompositor* comp, int64_t x, int64_t y,
                            int64_t w, int64_t h) {
    if (!comp || w <= 0 || h <= 0) return;
    if (comp->full_damage) {
        comp->dirty = 1;
        return;
    }
    int64_t x1 = x + w;
    int64_t y1 = y + h;
    if (x1 < x || y1 < y) return;
    region_add_rect(&comp->damage, WAYLANDD_DAMAGE_MAX_RECTS,
                    x, y, x1, y1,
                    (int64_t)comp->width, (int64_t)comp->height);
    if (comp->damage.count > 0) {
        comp->dirty = 1;
    }
}

void waylandd_damage_rect(WaylanddCompositor* comp, int32_t x, int32_t y,
                          int32_t w, int32_t h) {
    if (!comp || w <= 0 || h <= 0) return;
    waylandd_damage_rect64(comp, (int64_t)x, (int64_t)y,
                           (int64_t)w, (int64_t)h);
}

void waylandd_damage_full(WaylanddCompositor* comp) {
    if (!comp) return;
    comp->full_damage = 1;
    comp->damage.count = 0;
    if (comp->width > 0 && comp->height > 0) {
        comp->damage.rects[0] = (WaylanddRect){
            .x0 = 0,
            .y0 = 0,
            .x1 = (int32_t)comp->width,
            .y1 = (int32_t)comp->height,
            .valid = 1,
        };
        comp->damage.count = 1;
    }
    comp->dirty = 1;
}

static int surface_get_screen_origin(const WaylanddSurface* surface,
                                     int64_t* out_x, int64_t* out_y) {
    int64_t ox = 0;
    int64_t oy = 0;
    const WaylanddSurface* cur = surface;
    int depth = 0;
    while (cur && depth < 64) {
        if (cur->xdg_surface && cur->xdg_surface->toplevel) {
            const WaylanddToplevel* tl = cur->xdg_surface->toplevel;
            if (!tl->mapped) return 0;
            ox += (int64_t)tl->x;
            oy += (int64_t)tl->y;
            *out_x = ox;
            *out_y = oy;
            return 1;
        }
        if (cur->subsurface) {
            const WaylanddSubsurface* sub = cur->subsurface;
            if (!sub->parent || !sub->current_mapped) return 0;
            ox += (int64_t)sub->x;
            oy += (int64_t)sub->y;
            cur = sub->parent;
            depth++;
            continue;
        }
        return 0;
    }
    return 0;
}

static void damage_surface_tree(WaylanddCompositor* comp,
                                WaylanddSurface* surface,
                                int64_t ox, int64_t oy, int depth) {
    if (!comp || !surface || depth >= 64) return;
    if (surface->width > 0 && surface->height > 0) {
        waylandd_damage_rect64(comp, ox, oy,
                               (int64_t)surface->width,
                               (int64_t)surface->height);
    }
    WaylanddSubsurface* sub;
    wl_list_for_each(sub, &surface->subsurfaces_below, current_link) {
        if (sub->surface) {
            damage_surface_tree(comp, sub->surface,
                                ox + (int64_t)sub->x,
                                oy + (int64_t)sub->y, depth + 1);
        }
    }
    wl_list_for_each(sub, &surface->subsurfaces_above, current_link) {
        if (sub->surface) {
            damage_surface_tree(comp, sub->surface,
                                ox + (int64_t)sub->x,
                                oy + (int64_t)sub->y, depth + 1);
        }
    }
}

void waylandd_damage_toplevel(WaylanddCompositor* comp,
                              const WaylanddToplevel* tl) {
    if (!comp || !tl) return;
    if (tl->width > 0 && tl->height > 0) {
        int64_t x0 = (int64_t)tl->x - WAYLANDD_BORDER_W;
        int64_t y0 = (int64_t)tl->y - WAYLANDD_TITLEBAR_H - WAYLANDD_BORDER_W;
        int64_t w = (int64_t)tl->width + 2 * WAYLANDD_BORDER_W;
        int64_t h = (int64_t)tl->height + WAYLANDD_TITLEBAR_H
                    + 2 * WAYLANDD_BORDER_W;
        waylandd_damage_rect64(comp, x0, y0, w, h);
    }
    if (tl->xdg_surface && tl->xdg_surface->surface) {
        damage_surface_tree(comp, tl->xdg_surface->surface,
                            (int64_t)tl->x, (int64_t)tl->y, 0);
    }
}

void waylandd_damage_toplevel_chrome(WaylanddCompositor* comp,
                                     const WaylanddToplevel* tl) {
    if (!comp || !tl || tl->width <= 0 || tl->height <= 0) return;
    int64_t fx0 = (int64_t)tl->x - WAYLANDD_BORDER_W;
    int64_t fy0 = (int64_t)tl->y - WAYLANDD_TITLEBAR_H - WAYLANDD_BORDER_W;
    int64_t fw = (int64_t)tl->width + 2 * WAYLANDD_BORDER_W;
    // Top border + titlebar combined strip
    waylandd_damage_rect64(comp, fx0, fy0, fw,
                           WAYLANDD_TITLEBAR_H + WAYLANDD_BORDER_W);
    // Bottom border strip
    waylandd_damage_rect64(comp, fx0, (int64_t)tl->y + (int64_t)tl->height,
                           fw, WAYLANDD_BORDER_W);
    // Left border strip alongside client area
    waylandd_damage_rect64(comp, fx0, (int64_t)tl->y,
                           WAYLANDD_BORDER_W, (int64_t)tl->height);
    // Right border strip alongside client area
    waylandd_damage_rect64(comp, (int64_t)tl->x + (int64_t)tl->width,
                           (int64_t)tl->y,
                           WAYLANDD_BORDER_W, (int64_t)tl->height);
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

static void on_cached_buffer_destroy(struct wl_listener* listener,
                                     void* data) {
    (void)data;
    WaylanddSurface* surface = wl_container_of(
        listener, surface, cached_buffer_destroy_listener);
    surface->cached_buffer = NULL;
    surface->has_cached_buffer = 0;
}

static int subsurface_is_effectively_sync(const WaylanddSubsurface* sub) {
    const WaylanddSubsurface* cur = sub;
    int depth = 0;
    while (cur && depth < 64) {
        if (cur->sync) return 1;
        cur = (cur->parent && cur->parent->subsurface)
            ? cur->parent->subsurface : NULL;
        depth++;
    }
    return 0;
}

static void surface_destroy_resource(struct wl_resource* resource) {
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    wl_resource_set_user_data(resource, NULL);

    WaylanddCompositor* comp = surface->comp;
    int64_t ox = 0;
    int64_t oy = 0;
    if (surface_get_screen_origin(surface, &ox, &oy)) {
        damage_surface_tree(comp, surface, ox, oy, 0);
    }

    // Detach any child subsurfaces cleanly so destroying parent before child
    // never leaves dangling parent pointers or list links.
    WaylanddSubsurface* sub;
    WaylanddSubsurface* stmp;
    wl_list_for_each_safe(sub, stmp, &surface->subsurfaces_below, current_link) {
        wl_list_remove(&sub->current_link);
        wl_list_init(&sub->current_link);
        sub->current_mapped = 0;
        sub->parent = NULL;
    }
    wl_list_for_each_safe(sub, stmp, &surface->subsurfaces_above, current_link) {
        wl_list_remove(&sub->current_link);
        wl_list_init(&sub->current_link);
        sub->current_mapped = 0;
        sub->parent = NULL;
    }
    wl_list_for_each_safe(sub, stmp, &surface->pending_subsurfaces_below,
                          pending_link) {
        wl_list_remove(&sub->pending_link);
        wl_list_init(&sub->pending_link);
        sub->parent = NULL;
    }
    wl_list_for_each_safe(sub, stmp, &surface->pending_subsurfaces_above,
                          pending_link) {
        wl_list_remove(&sub->pending_link);
        wl_list_init(&sub->pending_link);
        sub->parent = NULL;
    }

    // Detach from parent if this surface itself is a subsurface.
    if (surface->subsurface) {
        WaylanddSubsurface* self_sub = surface->subsurface;
        if (!wl_list_empty(&self_sub->current_link)) {
            wl_list_remove(&self_sub->current_link);
            wl_list_init(&self_sub->current_link);
        }
        if (!wl_list_empty(&self_sub->pending_link)) {
            wl_list_remove(&self_sub->pending_link);
            wl_list_init(&self_sub->pending_link);
        }
        self_sub->current_mapped = 0;
        self_sub->parent = NULL;
        self_sub->surface = NULL;
        surface->subsurface = NULL;
    }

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
    if (comp->seat.cursor_surface == surface) {
        waylandd_seat_damage_cursor(&comp->seat);
        comp->seat.cursor_surface = NULL;
        comp->seat.cursor_hotspot_x = 0;
        comp->seat.cursor_hotspot_y = 0;
        waylandd_seat_sync_hw_cursor(&comp->seat, 1);
        waylandd_seat_damage_cursor(&comp->seat);
    }
    if (comp->seat.kbd_focus == surface) {
        waylandd_seat_set_kbd_focus(&comp->seat, NULL);
        waylandd_focus_topmost_toplevel(comp, lost_tl);
    }
    if (comp->seat.ptr_focus == surface) {
        comp->seat.ptr_focus = NULL;
        waylandd_seat_reset_cursor(&comp->seat);
    }
    clear_buffer_ref(&surface->buffer_resource,
                     &surface->buffer_destroy_listener);
    clear_buffer_ref(&surface->pending_buffer,
                     &surface->pending_buffer_destroy_listener);
    clear_buffer_ref(&surface->cached_buffer,
                     &surface->cached_buffer_destroy_listener);
    WaylanddFrameCallback* cb;
    WaylanddFrameCallback* tmp;
    wl_list_for_each_safe(cb, tmp, &surface->frame_callbacks, link) {
        wl_list_remove(&cb->link);
        wl_list_remove(&cb->comp_link);
        if (cb->resource) {
            wl_resource_set_user_data(cb->resource, NULL);
        }
        free(cb);
    }
    wl_list_for_each_safe(cb, tmp, &surface->pending_frame_callbacks, link) {
        wl_list_remove(&cb->link);
        wl_list_remove(&cb->comp_link);
        if (cb->resource) {
            wl_resource_set_user_data(cb->resource, NULL);
        }
        free(cb);
    }
    wl_list_for_each_safe(cb, tmp, &surface->cached_frame_callbacks, link) {
        wl_list_remove(&cb->link);
        wl_list_remove(&cb->comp_link);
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
        wl_list_remove(&cb->comp_link);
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
    wl_list_init(&cb->comp_link);
    wl_list_insert(surface->pending_frame_callbacks.prev, &cb->link);
    wl_resource_set_implementation(cb_res, NULL, cb, frame_callback_destroy);
}

static void surface_set_opaque_region(struct wl_client* client,
                                      struct wl_resource* resource,
                                      struct wl_resource* region_res) {
    (void)client;
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    if (region_res) {
        WaylanddRegion* reg = wl_resource_get_user_data(region_res);
        if (reg) {
            surface->pending_opaque_region = *reg;
        } else {
            region_clear(&surface->pending_opaque_region);
        }
    } else {
        region_clear(&surface->pending_opaque_region);
    }
    surface->has_pending_opaque_region = 1;
}

static void surface_set_input_region(struct wl_client* client,
                                     struct wl_resource* resource,
                                     struct wl_resource* region) {
    (void)client;
    (void)resource;
    (void)region;
}

static int validate_shm_buffer(struct wl_resource* surface_res,
                               struct wl_resource** buf_ref,
                               struct wl_listener* buf_listener,
                               int* has_buf_flag) {
    if (!*has_buf_flag || !*buf_ref) return 0;
    struct wl_shm_buffer* check_buf = wl_shm_buffer_get(*buf_ref);
    if (!check_buf) return 0;
    int32_t bw = wl_shm_buffer_get_width(check_buf);
    int32_t bh = wl_shm_buffer_get_height(check_buf);
    int32_t bstride = wl_shm_buffer_get_stride(check_buf);
    if (bw <= 0 || bh <= 0
        || bw > WAYLANDD_MAX_SURFACE_DIM
        || bh > WAYLANDD_MAX_SURFACE_DIM
        || (int64_t)bstride < (int64_t)bw * 4
        || (bstride % 4) != 0) {
        clear_buffer_ref(buf_ref, buf_listener);
        *has_buf_flag = 0;
        wl_resource_post_error(
            surface_res, WL_DISPLAY_ERROR_INVALID_OBJECT,
            "invalid shm buffer dimensions or stride");
        return -1;
    }
    return 0;
}

static int surface_cache_pending(WaylanddSurface* surface) {
    if (validate_shm_buffer(surface->resource, &surface->pending_buffer,
                            &surface->pending_buffer_destroy_listener,
                            &surface->has_pending_buffer) < 0) {
        return -1;
    }

    if (surface->has_pending_buffer) {
        if (surface->cached_buffer
            && surface->cached_buffer != surface->pending_buffer
            && surface->cached_buffer != surface->buffer_resource) {
            wl_buffer_send_release(surface->cached_buffer);
        }
        clear_buffer_ref(&surface->cached_buffer,
                         &surface->cached_buffer_destroy_listener);
        if (surface->pending_buffer) {
            surface->cached_buffer = surface->pending_buffer;
            clear_buffer_ref(&surface->pending_buffer,
                             &surface->pending_buffer_destroy_listener);
            surface->cached_buffer_destroy_listener.notify =
                on_cached_buffer_destroy;
            wl_resource_add_destroy_listener(
                surface->cached_buffer,
                &surface->cached_buffer_destroy_listener);
        }
        surface->has_cached_buffer = 1;
        surface->has_pending_buffer = 0;
    }

    if (surface->has_pending_damage && surface->pending_damage.valid) {
        rect_union_clamped(&surface->cached_damage,
                           surface->pending_damage.x0,
                           surface->pending_damage.y0,
                           surface->pending_damage.x1,
                           surface->pending_damage.y1,
                           WAYLANDD_MAX_SURFACE_DIM,
                           WAYLANDD_MAX_SURFACE_DIM);
        if (surface->cached_damage.valid) {
            surface->has_cached_damage = 1;
        }
    }
    surface->has_pending_damage = 0;
    surface->pending_damage.valid = 0;

    wl_list_insert_list(surface->cached_frame_callbacks.prev,
                        &surface->pending_frame_callbacks);
    wl_list_init(&surface->pending_frame_callbacks);

    if (surface->has_pending_opaque_region) {
        surface->cached_opaque_region = surface->pending_opaque_region;
        surface->has_cached_opaque_region = 1;
        surface->has_pending_opaque_region = 0;
    }

    surface->has_cached_state = 1;
    return 0;
}

static int surface_apply_state(WaylanddSurface* surface,
                               struct wl_resource** buf_ref,
                               struct wl_listener* buf_listener,
                               int* has_buf_flag,
                               WaylanddRect* damage_rect,
                               int* has_damage_flag,
                               WaylanddRegion* opaque_reg,
                               int* has_opaque_flag,
                               struct wl_list* frame_cb_list,
                               int depth);

static void commit_subsurface_child(WaylanddCompositor* comp,
                                    WaylanddSubsurface* sub,
                                    int mapped_origin,
                                    int64_t px, int64_t py,
                                    int depth) {
    if (!sub || !sub->surface) return;
    int newly_mapped = !sub->current_mapped;
    if (sub->has_pending_pos) {
        if (mapped_origin && sub->current_mapped) {
            damage_surface_tree(comp, sub->surface,
                                px + (int64_t)sub->x,
                                py + (int64_t)sub->y, depth);
        }
        sub->x = sub->pending_x;
        sub->y = sub->pending_y;
        sub->has_pending_pos = 0;
        if (mapped_origin) {
            damage_surface_tree(comp, sub->surface,
                                px + (int64_t)sub->x,
                                py + (int64_t)sub->y, depth);
        }
    }
    sub->current_mapped = 1;
    if (newly_mapped && mapped_origin) {
        damage_surface_tree(comp, sub->surface,
                            px + (int64_t)sub->x,
                            py + (int64_t)sub->y, depth);
    }
    if (sub->surface->has_cached_state) {
        sub->surface->has_cached_state = 0;
        (void)surface_apply_state(
            sub->surface,
            &sub->surface->cached_buffer,
            &sub->surface->cached_buffer_destroy_listener,
            &sub->surface->has_cached_buffer,
            &sub->surface->cached_damage,
            &sub->surface->has_cached_damage,
            &sub->surface->cached_opaque_region,
            &sub->surface->has_cached_opaque_region,
            &sub->surface->cached_frame_callbacks,
            depth);
    }
}

static void surface_commit_subsurfaces(WaylanddSurface* parent, int depth) {
    if (!parent || depth >= 64) return;
    WaylanddCompositor* comp = parent->comp;
    int64_t px = 0;
    int64_t py = 0;
    int mapped_origin = surface_get_screen_origin(parent, &px, &py);

    if (parent->subsurfaces_order_dirty) {
        WaylanddSubsurface* sub;
        WaylanddSubsurface* tmp;
        if (mapped_origin) {
            wl_list_for_each(sub, &parent->subsurfaces_below, current_link) {
                if (sub->surface) {
                    damage_surface_tree(comp, sub->surface,
                                        px + (int64_t)sub->x,
                                        py + (int64_t)sub->y, depth);
                }
            }
            wl_list_for_each(sub, &parent->subsurfaces_above, current_link) {
                if (sub->surface) {
                    damage_surface_tree(comp, sub->surface,
                                        px + (int64_t)sub->x,
                                        py + (int64_t)sub->y, depth);
                }
            }
        }
        wl_list_for_each_safe(sub, tmp, &parent->subsurfaces_below,
                              current_link) {
            wl_list_remove(&sub->current_link);
            wl_list_init(&sub->current_link);
        }
        wl_list_for_each_safe(sub, tmp, &parent->subsurfaces_above,
                              current_link) {
            wl_list_remove(&sub->current_link);
            wl_list_init(&sub->current_link);
        }
        wl_list_for_each(sub, &parent->pending_subsurfaces_below,
                         pending_link) {
            wl_list_insert(parent->subsurfaces_below.prev, &sub->current_link);
            sub->current_above = 0;
        }
        wl_list_for_each(sub, &parent->pending_subsurfaces_above,
                         pending_link) {
            wl_list_insert(parent->subsurfaces_above.prev, &sub->current_link);
            sub->current_above = 1;
        }
        parent->subsurfaces_order_dirty = 0;
    }

    WaylanddSubsurface* sub;
    WaylanddSubsurface* tmp;
    wl_list_for_each_safe(sub, tmp, &parent->subsurfaces_below, current_link) {
        commit_subsurface_child(comp, sub, mapped_origin, px, py, depth);
    }
    wl_list_for_each_safe(sub, tmp, &parent->subsurfaces_above, current_link) {
        commit_subsurface_child(comp, sub, mapped_origin, px, py, depth);
    }
}

static int surface_apply_state(WaylanddSurface* surface,
                               struct wl_resource** buf_ref,
                               struct wl_listener* buf_listener,
                               int* has_buf_flag,
                               WaylanddRect* damage_rect,
                               int* has_damage_flag,
                               WaylanddRegion* opaque_reg,
                               int* has_opaque_flag,
                               struct wl_list* frame_cb_list,
                               int depth) {
    WaylanddCompositor* comp = surface->comp;
    if (validate_shm_buffer(surface->resource, buf_ref,
                            buf_listener, has_buf_flag) < 0) {
        return -1;
    }

    int old_w = surface->width;
    int old_h = surface->height;
    int cursor_active = (surface->is_cursor
                         && comp->seat.cursor_surface == surface);
    if (cursor_active) {
        waylandd_seat_damage_cursor(&comp->seat);
    }

    if (surface->subsurface && surface->subsurface->has_pending_pos) {
        WaylanddSubsurface* sub = surface->subsurface;
        int64_t old_ox = 0;
        int64_t old_oy = 0;
        if (surface_get_screen_origin(surface, &old_ox, &old_oy)) {
            damage_surface_tree(comp, surface, old_ox, old_oy, depth);
        }
        sub->x = sub->pending_x;
        sub->y = sub->pending_y;
        sub->has_pending_pos = 0;
        int64_t new_ox = 0;
        int64_t new_oy = 0;
        if (surface_get_screen_origin(surface, &new_ox, &new_oy)) {
            damage_surface_tree(comp, surface, new_ox, new_oy, depth);
        }
    }

    int buffer_updated = 0;
    if (*has_buf_flag) {
        buffer_updated = 1;
        if (surface->buffer_resource
            && surface->buffer_resource != *buf_ref) {
            wl_buffer_send_release(surface->buffer_resource);
        }
        clear_buffer_ref(&surface->buffer_resource,
                         &surface->buffer_destroy_listener);
        if (*buf_ref) {
            surface->buffer_resource = *buf_ref;
            clear_buffer_ref(buf_ref, buf_listener);
            surface->buffer_destroy_listener.notify =
                on_committed_buffer_destroy;
            wl_resource_add_destroy_listener(
                surface->buffer_resource, &surface->buffer_destroy_listener);
            struct wl_shm_buffer* shm_buf =
                wl_shm_buffer_get(surface->buffer_resource);
            if (shm_buf) {
                surface->width = wl_shm_buffer_get_width(shm_buf);
                surface->height = wl_shm_buffer_get_height(shm_buf);
                surface->buffer_format = wl_shm_buffer_get_format(shm_buf);
            }
        } else {
            surface->width = 0;
            surface->height = 0;
            surface->buffer_format = 0U;
        }
        *has_buf_flag = 0;
    }

    if (*has_opaque_flag) {
        surface->opaque_region = *opaque_reg;
        *has_opaque_flag = 0;
    }

    int had_frame_callbacks = !wl_list_empty(frame_cb_list);
    WaylanddFrameCallback* cb;
    WaylanddFrameCallback* ctmp;
    wl_list_for_each_safe(cb, ctmp, frame_cb_list, link) {
        wl_list_remove(&cb->link);
        wl_list_insert(surface->frame_callbacks.prev, &cb->link);
        wl_list_remove(&cb->comp_link);
        wl_list_insert(comp->active_frame_callbacks.prev, &cb->comp_link);
    }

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
                } else if (*has_damage_flag && damage_rect->valid) {
                    int32_t dx0 = damage_rect->x0;
                    int32_t dy0 = damage_rect->y0;
                    int32_t dx1 = damage_rect->x1;
                    int32_t dy1 = damage_rect->y1;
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
    } else if (surface->subsurface) {
        int64_t ox = 0;
        int64_t oy = 0;
        if (surface_get_screen_origin(surface, &ox, &oy)) {
            if (surface->buffer_resource && surface->width > 0
                && surface->height > 0) {
                int size_changed = (old_w != surface->width
                                    || old_h != surface->height);
                if (size_changed) {
                    if (old_w > 0 && old_h > 0) {
                        waylandd_damage_rect64(comp, ox, oy,
                                               (int64_t)old_w, (int64_t)old_h);
                    }
                    waylandd_damage_rect64(comp, ox, oy,
                                           (int64_t)surface->width,
                                           (int64_t)surface->height);
                } else if (*has_damage_flag && damage_rect->valid) {
                    int32_t dx0 = damage_rect->x0;
                    int32_t dy0 = damage_rect->y0;
                    int32_t dx1 = damage_rect->x1;
                    int32_t dy1 = damage_rect->y1;
                    if (dx1 > surface->width) dx1 = surface->width;
                    if (dy1 > surface->height) dy1 = surface->height;
                    if (dx0 < dx1 && dy0 < dy1) {
                        waylandd_damage_rect64(comp, ox + (int64_t)dx0,
                                               oy + (int64_t)dy0,
                                               (int64_t)(dx1 - dx0),
                                               (int64_t)(dy1 - dy0));
                    }
                } else if (buffer_updated) {
                    waylandd_damage_rect64(comp, ox, oy,
                                           (int64_t)surface->width,
                                           (int64_t)surface->height);
                }
            } else if (old_w > 0 && old_h > 0) {
                waylandd_damage_rect64(comp, ox, oy,
                                       (int64_t)old_w, (int64_t)old_h);
                damage_surface_tree(comp, surface, ox, oy, depth);
            }
        }
    } else if (cursor_active) {
        waylandd_seat_sync_hw_cursor(&comp->seat, 1);
        waylandd_seat_damage_cursor(&comp->seat);
    }

    *has_damage_flag = 0;
    damage_rect->valid = 0;

    surface_commit_subsurfaces(surface, depth + 1);

    if (had_frame_callbacks) {
        comp->dirty = 1;
    }
    return 0;
}

static void surface_commit(struct wl_client* client,
                           struct wl_resource* resource) {
    (void)client;
    WaylanddSurface* surface = wl_resource_get_user_data(resource);
    if (!surface) return;

    if (surface->subsurface
        && subsurface_is_effectively_sync(surface->subsurface)) {
        (void)surface_cache_pending(surface);
        return;
    }

    if (surface->has_cached_state) {
        if (surface_cache_pending(surface) < 0) return;
        surface->has_cached_state = 0;
        (void)surface_apply_state(
            surface,
            &surface->cached_buffer,
            &surface->cached_buffer_destroy_listener,
            &surface->has_cached_buffer,
            &surface->cached_damage,
            &surface->has_cached_damage,
            &surface->cached_opaque_region,
            &surface->has_cached_opaque_region,
            &surface->cached_frame_callbacks,
            0);
    } else {
        (void)surface_apply_state(
            surface,
            &surface->pending_buffer,
            &surface->pending_buffer_destroy_listener,
            &surface->has_pending_buffer,
            &surface->pending_damage,
            &surface->has_pending_damage,
            &surface->pending_opaque_region,
            &surface->has_pending_opaque_region,
            &surface->pending_frame_callbacks,
            0);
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

static void region_destroy_resource(struct wl_resource* resource) {
    WaylanddRegion* reg = wl_resource_get_user_data(resource);
    if (reg) {
        wl_resource_set_user_data(resource, NULL);
        free(reg);
    }
}

static void region_destroy(struct wl_client* client,
                           struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void region_add(struct wl_client* client, struct wl_resource* resource,
                       int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    WaylanddRegion* reg = wl_resource_get_user_data(resource);
    if (!reg || width <= 0 || height <= 0) return;
    int64_t x0 = (int64_t)x;
    int64_t y0 = (int64_t)y;
    int64_t x1 = x0 + (int64_t)width;
    int64_t y1 = y0 + (int64_t)height;
    region_add_rect(reg, WAYLANDD_REGION_MAX_RECTS,
                    x0, y0, x1, y1,
                    WAYLANDD_MAX_SURFACE_DIM, WAYLANDD_MAX_SURFACE_DIM);
}

static void region_subtract(struct wl_client* client,
                            struct wl_resource* resource,
                            int32_t x, int32_t y,
                            int32_t width, int32_t height) {
    (void)client;
    WaylanddRegion* reg = wl_resource_get_user_data(resource);
    if (!reg || width <= 0 || height <= 0) return;
    int64_t x0 = (int64_t)x;
    int64_t y0 = (int64_t)y;
    int64_t x1 = x0 + (int64_t)width;
    int64_t y1 = y0 + (int64_t)height;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > WAYLANDD_MAX_SURFACE_DIM) x1 = WAYLANDD_MAX_SURFACE_DIM;
    if (y1 > WAYLANDD_MAX_SURFACE_DIM) y1 = WAYLANDD_MAX_SURFACE_DIM;
    if (x0 >= x1 || y0 >= y1) return;
    WaylanddRect sub = { (int32_t)x0, (int32_t)y0, (int32_t)x1, (int32_t)y1, 1 };
    region_subtract_rect(reg, &sub);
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
    wl_list_init(&surface->cached_frame_callbacks);
    wl_list_init(&surface->subsurfaces_below);
    wl_list_init(&surface->subsurfaces_above);
    wl_list_init(&surface->pending_subsurfaces_below);
    wl_list_init(&surface->pending_subsurfaces_above);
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
    WaylanddRegion* reg = calloc(1U, sizeof(*reg));
    if (!reg) {
        wl_resource_destroy(reg_res);
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_resource_set_implementation(reg_res, &g_region_impl, reg,
                                   region_destroy_resource);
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

static void subsurface_destroy_resource(struct wl_resource* resource) {
    WaylanddSubsurface* sub = wl_resource_get_user_data(resource);
    if (!sub) return;
    wl_resource_set_user_data(resource, NULL);

    if (sub->surface && sub->current_mapped) {
        int64_t ox = 0;
        int64_t oy = 0;
        if (surface_get_screen_origin(sub->surface, &ox, &oy)) {
            damage_surface_tree(sub->comp, sub->surface, ox, oy, 0);
        }
    }
    if (!wl_list_empty(&sub->current_link)) {
        wl_list_remove(&sub->current_link);
        wl_list_init(&sub->current_link);
    }
    if (!wl_list_empty(&sub->pending_link)) {
        wl_list_remove(&sub->pending_link);
        wl_list_init(&sub->pending_link);
    }
    if (sub->surface) {
        sub->surface->subsurface = NULL;
        sub->surface = NULL;
    }
    sub->parent = NULL;
    free(sub);
}

static void subsurface_destroy(struct wl_client* client,
                               struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void subsurface_set_position(struct wl_client* client,
                                    struct wl_resource* resource,
                                    int32_t x, int32_t y) {
    (void)client;
    WaylanddSubsurface* sub = wl_resource_get_user_data(resource);
    if (!sub) return;
    sub->pending_x = x;
    sub->pending_y = y;
    sub->has_pending_pos = 1;
}

static void subsurface_place_relative(struct wl_resource* resource,
                                      struct wl_resource* sibling_res,
                                      int above) {
    WaylanddSubsurface* sub = wl_resource_get_user_data(resource);
    if (!sub) return;
    if (!sub->parent || !sub->surface) return;

    WaylanddSurface* sibling_surf = sibling_res
        ? wl_resource_get_user_data(sibling_res) : NULL;
    if (!sibling_surf || sibling_surf == sub->surface) {
        wl_resource_post_error(
            resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
            "invalid sibling surface");
        return;
    }

    WaylanddSurface* parent = sub->parent;
    if (sibling_surf == parent) {
        wl_list_remove(&sub->pending_link);
        if (above) {
            wl_list_insert(&parent->pending_subsurfaces_above,
                           &sub->pending_link);
            sub->pending_above = 1;
        } else {
            wl_list_insert(parent->pending_subsurfaces_below.prev,
                           &sub->pending_link);
            sub->pending_above = 0;
        }
        parent->subsurfaces_order_dirty = 1;
        return;
    }

    WaylanddSubsurface* sib = sibling_surf->subsurface;
    if (!sib || sib->parent != parent) {
        wl_resource_post_error(
            resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
            "surface is not a sibling or parent");
        return;
    }

    wl_list_remove(&sub->pending_link);
    if (above) {
        wl_list_insert(&sib->pending_link, &sub->pending_link);
    } else {
        wl_list_insert(sib->pending_link.prev, &sub->pending_link);
    }
    sub->pending_above = sib->pending_above;
    parent->subsurfaces_order_dirty = 1;
}

static void subsurface_place_above(struct wl_client* client,
                                   struct wl_resource* resource,
                                   struct wl_resource* sibling) {
    (void)client;
    subsurface_place_relative(resource, sibling, 1);
}

static void subsurface_place_below(struct wl_client* client,
                                   struct wl_resource* resource,
                                   struct wl_resource* sibling) {
    (void)client;
    subsurface_place_relative(resource, sibling, 0);
}

static void subsurface_set_sync(struct wl_client* client,
                                struct wl_resource* resource) {
    (void)client;
    WaylanddSubsurface* sub = wl_resource_get_user_data(resource);
    if (!sub) return;
    sub->sync = 1;
}

static void subsurface_set_desync(struct wl_client* client,
                                  struct wl_resource* resource) {
    (void)client;
    WaylanddSubsurface* sub = wl_resource_get_user_data(resource);
    if (!sub) return;
    sub->sync = 0;
}

static const struct wl_subsurface_interface g_subsurface_impl = {
    .destroy = subsurface_destroy,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place_above,
    .place_below = subsurface_place_below,
    .set_sync = subsurface_set_sync,
    .set_desync = subsurface_set_desync,
};

static void subcompositor_destroy(struct wl_client* client,
                                  struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void subcompositor_get_subsurface(struct wl_client* client,
                                         struct wl_resource* resource,
                                         uint32_t id,
                                         struct wl_resource* surface_res,
                                         struct wl_resource* parent_res) {
    WaylanddCompositor* comp = wl_resource_get_user_data(resource);
    WaylanddSurface* surface = surface_res
        ? wl_resource_get_user_data(surface_res) : NULL;
    WaylanddSurface* parent = parent_res
        ? wl_resource_get_user_data(parent_res) : NULL;
    if (!surface || !parent) {
        wl_resource_post_error(
            resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
            "invalid surface or parent");
        return;
    }
    if (surface == parent) {
        wl_resource_post_error(
            resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
            "surface cannot be its own parent");
        return;
    }
    if (surface->xdg_surface != NULL
        || surface->subsurface != NULL
        || surface->is_cursor) {
        wl_resource_post_error(
            resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
            "surface already has a role");
        return;
    }

    // Cycle detection: reject if parent is a descendant of surface.
    WaylanddSurface* anc = parent;
    int depth = 0;
    while (anc && depth < 64) {
        if (anc == surface) {
            wl_resource_post_error(
                resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                "subsurface cycle detected");
            return;
        }
        anc = anc->subsurface ? anc->subsurface->parent : NULL;
        depth++;
    }
    if (depth >= 64) {
        wl_resource_post_error(
            resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
            "subsurface depth limit exceeded");
        return;
    }

    struct wl_resource* sub_res = wl_resource_create(
        client, &wl_subsurface_interface,
        wl_resource_get_version(resource), id);
    if (!sub_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    WaylanddSubsurface* sub = calloc(1U, sizeof(*sub));
    if (!sub) {
        wl_resource_destroy(sub_res);
        wl_resource_post_no_memory(resource);
        return;
    }
    sub->comp = comp;
    sub->surface = surface;
    sub->parent = parent;
    sub->resource = sub_res;
    sub->sync = 1;
    sub->pending_above = 1;
    sub->current_above = 1;
    wl_list_init(&sub->current_link);
    wl_list_insert(parent->pending_subsurfaces_above.prev, &sub->pending_link);
    parent->subsurfaces_order_dirty = 1;
    surface->subsurface = sub;
    wl_resource_set_implementation(
        sub_res, &g_subsurface_impl, sub, subsurface_destroy_resource);
}

static const struct wl_subcompositor_interface g_subcompositor_impl = {
    .destroy = subcompositor_destroy,
    .get_subsurface = subcompositor_get_subsurface,
};

static void bind_subcompositor(struct wl_client* client, void* data,
                               uint32_t version, uint32_t id) {
    uint32_t v = version < 1U ? version : 1U;
    struct wl_resource* res = wl_resource_create(
        client, &wl_subcompositor_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &g_subcompositor_impl, data, NULL);
}

static int on_repaint_timer(void* data) {
    WaylanddCompositor* comp = (WaylanddCompositor*)data;
    comp->repaint_scheduled = 0;
    if (comp->dirty) {
        waylandd_repaint(comp);
    }
    return 0;
}

int waylandd_compositor_init(WaylanddCompositor* comp) {
    wl_list_init(&comp->surfaces);
    wl_list_init(&comp->toplevels);
    wl_list_init(&comp->output_resources);
    wl_list_init(&comp->active_frame_callbacks);
    comp->repaint_timer = wl_event_loop_add_timer(
        comp->loop, on_repaint_timer, comp);
    comp->last_present_ns = 0ULL;
    comp->repaint_scheduled = 0;
    if (!wl_global_create(comp->display, &wl_compositor_interface, 4,
                          comp, bind_compositor)) {
        return -1;
    }
    if (!wl_global_create(comp->display, &wl_subcompositor_interface, 1,
                          comp, bind_subcompositor)) {
        return -1;
    }
    if (!wl_global_create(comp->display, &wl_output_interface, 3,
                          comp, bind_output)) {
        return -1;
    }
    waylandd_damage_full(comp);
    return 0;
}

void waylandd_compositor_cleanup(WaylanddCompositor* comp) {
    if (!comp) return;
    if (comp->repaint_timer) {
        wl_event_source_remove(comp->repaint_timer);
        comp->repaint_timer = NULL;
    }
    comp->repaint_scheduled = 0;
}

void waylandd_maybe_repaint(WaylanddCompositor* comp) {
    if (!comp || !comp->dirty) return;
    if (comp->repaint_scheduled) return;
    static const uint64_t kFramePeriodNs = 16666667ULL;
    uint64_t now_ns = waylandd_backend_monotonic_ns();
    if (comp->last_present_ns == 0ULL
        || now_ns <= comp->last_present_ns
        || (now_ns - comp->last_present_ns) >= kFramePeriodNs
        || !comp->repaint_timer) {
        waylandd_repaint(comp);
        return;
    }
    uint64_t rem_ns = kFramePeriodNs - (now_ns - comp->last_present_ns);
    int delay_ms = (int)((rem_ns + 999999ULL) / 1000000ULL);
    if (delay_ms < 1) delay_ms = 1;
    if (delay_ms > 17) delay_ms = 17;
    comp->repaint_scheduled = 1;
    wl_event_source_timer_update(comp->repaint_timer, delay_ms);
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

    int64_t count = x1 - x0;
    uint64_t pair = ((uint64_t)color << 32) | (uint64_t)color;
    for (int64_t py = y0; py < y1; py++) {
        uint32_t* row = pixels + (size_t)py * (size_t)pitch + (size_t)x0;
        int64_t i = 0;
        if (count >= 2 && (((uintptr_t)row & 7U) != 0U)) {
            row[0] = color;
            i = 1;
        }
        int64_t rem = count - i;
        if (rem >= 2) {
            uint64_t* r64 = (uint64_t*)(row + i);
            int64_t pairs = rem / 2;
            for (int64_t p = 0; p < pairs; p++) {
                r64[p] = pair;
            }
            i += pairs * 2;
        }
        if (i < count) {
            row[i] = color;
        }
    }
}

static inline uint32_t blend_premul_argb_swar(uint32_t dst, uint32_t src) {
    uint32_t inv = 255U - (src >> 24);
    uint64_t d64 = ((uint64_t)(dst & 0x00FF0000U) << 16)
                 | ((uint64_t)(dst & 0x0000FF00U) << 8)
                 | (uint64_t)(dst & 0x000000FFU);
    uint64_t prod = d64 * (uint64_t)inv + 0x0000008000800080ULL;
    uint64_t res = ((prod + ((prod >> 8) & 0x000000FF00FF00FFULL)) >> 8)
                   & 0x000000FF00FF00FFULL;
    uint64_t s64 = ((uint64_t)(src & 0x00FF0000U) << 16)
                 | ((uint64_t)(src & 0x0000FF00U) << 8)
                 | (uint64_t)(src & 0x000000FFU);
    uint64_t sum = res + s64;
    uint64_t ov = sum & 0x0000010001000100ULL;
    sum |= ov - (ov >> 8);
    return 0xFF000000U
         | (uint32_t)((sum >> 16) & 0x00FF0000U)
         | (uint32_t)((sum >> 8) & 0x0000FF00U)
         | (uint32_t)(sum & 0x000000FFU);
}

static inline uint64_t blend_premul_argb_pair_same_alpha(uint64_t d2,
                                                         uint64_t s2,
                                                         uint32_t inv) {
    uint64_t d_rb = d2 & 0x00FF00FF00FF00FFULL;
    uint64_t d_g = (d2 >> 8) & 0x000000FF000000FFULL;
    uint64_t p_rb = d_rb * (uint64_t)inv + 0x0080008000800080ULL;
    uint64_t r_rb = ((p_rb + ((p_rb >> 8) & 0x00FF00FF00FF00FFULL)) >> 8)
                    & 0x00FF00FF00FF00FFULL;
    uint64_t p_g = d_g * (uint64_t)inv + 0x0000008000000080ULL;
    uint64_t r_g = ((p_g + ((p_g >> 8) & 0x000000FF000000FFULL)) >> 8)
                   & 0x000000FF000000FFULL;

    uint64_t sum_rb = r_rb + (s2 & 0x00FF00FF00FF00FFULL);
    uint64_t ov_rb = sum_rb & 0x0100010001000100ULL;
    sum_rb = (sum_rb | (ov_rb - (ov_rb >> 8))) & 0x00FF00FF00FF00FFULL;

    uint64_t sum_g = r_g + ((s2 >> 8) & 0x000000FF000000FFULL);
    uint64_t ov_g = sum_g & 0x0000010000000100ULL;
    sum_g = (sum_g | (ov_g - (ov_g >> 8))) & 0x000000FF000000FFULL;

    return 0xFF000000FF000000ULL | sum_rb | (sum_g << 8);
}

static void blend_argb_scanline(uint32_t* drow, const uint32_t* sp,
                                int32_t count) {
    int32_t i = 0;
    for (; i + 1 < count; i += 2) {
        uint64_t s2;
        memcpy(&s2, sp + i, sizeof(s2));
        if (s2 == 0ULL) continue;
        if ((s2 & 0xFF000000FF000000ULL) == 0xFF000000FF000000ULL) {
            memcpy(drow + i, &s2, sizeof(s2));
            continue;
        }
        uint32_t s0 = (uint32_t)s2;
        uint32_t s1 = (uint32_t)(s2 >> 32);
        uint32_t a0 = s0 >> 24;
        uint32_t a1 = s1 >> 24;
        if (a0 == a1 && a0 > 0U && a0 < 255U) {
            uint64_t d2;
            memcpy(&d2, drow + i, sizeof(d2));
            uint64_t out2 = blend_premul_argb_pair_same_alpha(
                d2, s2, 255U - a0);
            memcpy(drow + i, &out2, sizeof(out2));
        } else {
            if (s0 != 0U) {
                drow[i] = (a0 == 255U) ? s0
                                       : blend_premul_argb_swar(drow[i], s0);
            }
            if (s1 != 0U) {
                drow[i + 1] = (a1 == 255U)
                    ? s1 : blend_premul_argb_swar(drow[i + 1], s1);
            }
        }
    }
    if (i < count) {
        uint32_t s = sp[i];
        if (s != 0U) {
            drow[i] = (s >= 0xFF000000U) ? s
                                         : blend_premul_argb_swar(drow[i], s);
        }
    }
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

static void blit_surface_clipped(uint32_t* target, uint32_t dst_pitch,
                                 const WaylanddRect* clip,
                                 WaylanddSurface* surf,
                                 int64_t dst_x0, int64_t dst_y0) {
    if (!surf || !surf->buffer_resource) return;
    if (surf->width <= 0 || surf->height <= 0) return;
    if (dst_x0 >= clip->x1 || dst_y0 >= clip->y1
        || dst_x0 + (int64_t)surf->width <= clip->x0
        || dst_y0 + (int64_t)surf->height <= clip->y0) {
        return;
    }

    struct wl_shm_buffer* shm_buf = wl_shm_buffer_get(surf->buffer_resource);
    if (!shm_buf) return;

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
        int64_t vis_x0 = dst_x0 > clip->x0 ? dst_x0 : clip->x0;
        int64_t vis_y0 = dst_y0 > clip->y0 ? dst_y0 : clip->y0;
        int64_t vis_x1 = (dst_x0 + bw) < clip->x1
                             ? (dst_x0 + bw) : clip->x1;
        int64_t vis_y1 = (dst_y0 + bh) < clip->y1
                             ? (dst_y0 + bh) : clip->y1;

        if (vis_x0 < vis_x1 && vis_y0 < vis_y1) {
            int32_t sx_start = (int32_t)(vis_x0 - dst_x0);
            int32_t sx_count = (int32_t)(vis_x1 - vis_x0);
            int32_t sy_start = (int32_t)(vis_y0 - dst_y0);
            int32_t sy_end = (int32_t)(vis_y1 - dst_y0);

            if (fmt == WL_SHM_FORMAT_XRGB8888) {
                size_t row_bytes = (size_t)sx_count * sizeof(uint32_t);
                if (vis_x0 == 0 && sx_start == 0
                    && sx_count == (int32_t)dst_pitch
                    && (size_t)src_stride == (size_t)dst_pitch * sizeof(uint32_t)) {
                    size_t total_bytes =
                        (size_t)(sy_end - sy_start) * row_bytes;
                    uint32_t* dbase = target
                        + (size_t)(dst_y0 + sy_start) * (size_t)dst_pitch;
                    const uint8_t* sbase =
                        src_base + (size_t)sy_start * (size_t)src_stride;
                    memcpy(dbase, sbase, total_bytes);
                } else {
                    for (int32_t sy = sy_start; sy < sy_end; sy++) {
                        size_t dy = (size_t)(dst_y0 + sy);
                        const uint32_t* srow = (const uint32_t*)(
                            src_base + (size_t)sy * (size_t)src_stride);
                        uint32_t* drow = target + dy * (size_t)dst_pitch
                                         + (size_t)vis_x0;
                        memcpy(drow, srow + (size_t)sx_start, row_bytes);
                    }
                }
            } else if (fmt == WL_SHM_FORMAT_ARGB8888) {
                for (int32_t sy = sy_start; sy < sy_end; sy++) {
                    size_t dy = (size_t)(dst_y0 + sy);
                    const uint32_t* srow = (const uint32_t*)(
                        src_base + (size_t)sy * (size_t)src_stride);
                    uint32_t* drow = target + dy * (size_t)dst_pitch
                                     + (size_t)vis_x0;
                    blend_argb_scanline(drow, srow + (size_t)sx_start,
                                        sx_count);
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

static void render_surface_tree(uint32_t* target, uint32_t dst_pitch,
                                const WaylanddRect* clip,
                                WaylanddSurface* surf,
                                int64_t ox, int64_t oy, int depth) {
    if (!surf || !surf->buffer_resource || depth >= 64) return;
    WaylanddSubsurface* sub;
    wl_list_for_each(sub, &surf->subsurfaces_below, current_link) {
        if (sub->surface) {
            render_surface_tree(target, dst_pitch, clip, sub->surface,
                                ox + (int64_t)sub->x,
                                oy + (int64_t)sub->y, depth + 1);
        }
    }
    blit_surface_clipped(target, dst_pitch, clip, surf, ox, oy);
    wl_list_for_each(sub, &surf->subsurfaces_above, current_link) {
        if (sub->surface) {
            render_surface_tree(target, dst_pitch, clip, sub->surface,
                                ox + (int64_t)sub->x,
                                oy + (int64_t)sub->y, depth + 1);
        }
    }
}

static void draw_toplevel_frame_clipped(uint32_t* target, uint32_t dst_pitch,
                                        const WaylanddRect* clip,
                                        const WaylanddToplevel* tl,
                                        int focused) {
    int64_t frame_x0 = (int64_t)tl->x - WAYLANDD_BORDER_W;
    int64_t frame_y0 = (int64_t)tl->y - WAYLANDD_TITLEBAR_H - WAYLANDD_BORDER_W;
    int64_t frame_w = (int64_t)tl->width + 2 * WAYLANDD_BORDER_W;
    int64_t frame_h = (int64_t)tl->height + WAYLANDD_TITLEBAR_H
                      + 2 * WAYLANDD_BORDER_W;
    if (frame_x0 >= clip->x1 || frame_y0 >= clip->y1
        || frame_x0 + frame_w <= clip->x0
        || frame_y0 + frame_h <= clip->y0) {
        return;
    }

    uint32_t border_col = focused ? 0xFF5882B4U : 0xFF384454U;
    uint32_t title_col = focused ? 0xFF2E3B4EU : 0xFF222A35U;

    // 4 thin border strips only — never overdraw the interior client rect.
    fill_rect_clipped(target, dst_pitch, clip,
                      frame_x0, frame_y0, frame_w, WAYLANDD_BORDER_W,
                      border_col);
    fill_rect_clipped(target, dst_pitch, clip,
                      frame_x0, frame_y0 + frame_h - WAYLANDD_BORDER_W,
                      frame_w, WAYLANDD_BORDER_W, border_col);
    int64_t side_h = frame_h - 2 * WAYLANDD_BORDER_W;
    if (side_h > 0) {
        fill_rect_clipped(target, dst_pitch, clip,
                          frame_x0, frame_y0 + WAYLANDD_BORDER_W,
                          WAYLANDD_BORDER_W, side_h, border_col);
        fill_rect_clipped(target, dst_pitch, clip,
                          frame_x0 + frame_w - WAYLANDD_BORDER_W,
                          frame_y0 + WAYLANDD_BORDER_W,
                          WAYLANDD_BORDER_W, side_h, border_col);
    }
    fill_rect_clipped(target, dst_pitch, clip,
                      (int64_t)tl->x, (int64_t)tl->y - WAYLANDD_TITLEBAR_H,
                      (int64_t)tl->width, WAYLANDD_TITLEBAR_H, title_col);
    draw_close_button(target, dst_pitch, clip, tl, focused);
}

static void subtract_toplevel_opaque(WaylanddRegion* uncovered,
                                     const WaylanddToplevel* tl,
                                     int32_t fb_w, int32_t fb_h) {
    if (!tl || !tl->xdg_surface || !tl->xdg_surface->surface) return;
    WaylanddSurface* surf = tl->xdg_surface->surface;
    if (tl->width <= 0 || tl->height <= 0) return;

    int64_t fx0 = (int64_t)tl->x - WAYLANDD_BORDER_W;
    int64_t fy0 = (int64_t)tl->y - WAYLANDD_TITLEBAR_H - WAYLANDD_BORDER_W;
    int64_t fx1 = (int64_t)tl->x + (int64_t)tl->width + WAYLANDD_BORDER_W;
    int64_t fy1 = (int64_t)tl->y + (int64_t)tl->height + WAYLANDD_BORDER_W;
    if (fx0 < 0) fx0 = 0;
    if (fy0 < 0) fy0 = 0;
    if (fx1 > fb_w) fx1 = fb_w;
    if (fy1 > fb_h) fy1 = fb_h;
    if (fx0 >= fx1 || fy0 >= fy1) return;

    // XRGB8888 client surface + opaque SSD chrome = entire window frame is opaque.
    if (surf->buffer_format == WL_SHM_FORMAT_XRGB8888) {
        WaylanddRect full_r = {
            (int32_t)fx0, (int32_t)fy0, (int32_t)fx1, (int32_t)fy1, 1,
        };
        region_subtract_rect(uncovered, &full_r);
        return;
    }

    // Always subtract opaque top border + titlebar strip.
    int64_t tb_y1 = (int64_t)tl->y;
    if (tb_y1 > fb_h) tb_y1 = fb_h;
    if (fy0 < tb_y1) {
        WaylanddRect tb_r = {
            (int32_t)fx0, (int32_t)fy0, (int32_t)fx1, (int32_t)tb_y1, 1,
        };
        region_subtract_rect(uncovered, &tb_r);
    }

    // Subtract explicit client opaque region rects (clamped to surface bounds).
    for (int i = 0; i < surf->opaque_region.count; i++) {
        const WaylanddRect* o = &surf->opaque_region.rects[i];
        int64_t ox0 = (int64_t)tl->x + (int64_t)(o->x0 > 0 ? o->x0 : 0);
        int64_t oy0 = (int64_t)tl->y + (int64_t)(o->y0 > 0 ? o->y0 : 0);
        int64_t ox1 = (int64_t)tl->x + (int64_t)(o->x1 < tl->width ? o->x1 : tl->width);
        int64_t oy1 = (int64_t)tl->y + (int64_t)(o->y1 < tl->height ? o->y1 : tl->height);
        if (ox0 < 0) ox0 = 0;
        if (oy0 < 0) oy0 = 0;
        if (ox1 > fb_w) ox1 = fb_w;
        if (oy1 > fb_h) oy1 = fb_h;
        if (ox0 < ox1 && oy0 < oy1) {
            WaylanddRect or_r = {
                (int32_t)ox0, (int32_t)oy0, (int32_t)ox1, (int32_t)oy1, 1,
            };
            region_subtract_rect(uncovered, &or_r);
        }
    }
}

void waylandd_repaint(WaylanddCompositor* comp) {
    if (!comp->dirty) return;
    comp->dirty = 0;

    WaylanddRegion damage;
    if (comp->full_damage) {
        damage.count = 0;
        if (comp->width > 0 && comp->height > 0) {
            damage.rects[0] = (WaylanddRect){
                .x0 = 0,
                .y0 = 0,
                .x1 = (int32_t)comp->width,
                .y1 = (int32_t)comp->height,
                .valid = 1,
            };
            damage.count = 1;
        }
    } else {
        damage = comp->damage;
    }
    comp->full_damage = 0;
    comp->damage.count = 0;

    if (damage.count > 0) {
        if (!comp->fb_pixels) {
            comp->fb_pixels = malloc(comp->fb_bytes);
            if (!comp->fb_pixels) goto send_callbacks;
            damage.rects[0] = (WaylanddRect){
                0, 0, (int32_t)comp->width, (int32_t)comp->height, 1,
            };
            damage.count = 1;
        }

        uint32_t* target = comp->fb_pixels;
        uint32_t dst_pitch = comp->stride / 4U;

        enum { MAX_OCCL_LAYERS = 32 };
        WaylanddToplevel* vis_tls[MAX_OCCL_LAYERS];
        int vis_count = 0;
        int overflow = 0;
        WaylanddToplevel* tl;
        wl_list_for_each(tl, &comp->toplevels, link) {
            if (!tl->mapped || !tl->xdg_surface || !tl->xdg_surface->surface) {
                continue;
            }
            if (!tl->xdg_surface->surface->buffer_resource) continue;
            if (vis_count < MAX_OCCL_LAYERS) {
                vis_tls[vis_count++] = tl;
            } else {
                overflow = 1;
            }
        }

        for (int di = 0; di < damage.count; di++) {
            const WaylanddRect clip = damage.rects[di];
            if (!clip.valid || clip.x0 >= clip.x1 || clip.y0 >= clip.y1) {
                continue;
            }

            if (!overflow) {
                WaylanddRegion layer_clips[MAX_OCCL_LAYERS];
                WaylanddRegion uncovered;
                uncovered.rects[0] = clip;
                uncovered.count = 1;

                for (int idx = vis_count - 1; idx >= 0; idx--) {
                    layer_clips[idx] = uncovered;
                    if (uncovered.count > 0) {
                        subtract_toplevel_opaque(
                            &uncovered, vis_tls[idx],
                            (int32_t)comp->width, (int32_t)comp->height);
                    }
                }

                for (int ui = 0; ui < uncovered.count; ui++) {
                    fill_rect_clipped(target, dst_pitch, &uncovered.rects[ui],
                                      0, 0,
                                      (int64_t)comp->width,
                                      (int64_t)comp->height,
                                      0xFF182028U);
                }

                for (int idx = 0; idx < vis_count; idx++) {
                    if (layer_clips[idx].count == 0) continue;
                    WaylanddToplevel* cur = vis_tls[idx];
                    WaylanddSurface* surf = cur->xdg_surface->surface;
                    int focused = (comp->seat.kbd_focus == surf);
                    for (int ri = 0; ri < layer_clips[idx].count; ri++) {
                        const WaylanddRect* rc = &layer_clips[idx].rects[ri];
                        draw_toplevel_frame_clipped(
                            target, dst_pitch, rc, cur, focused);
                        render_surface_tree(target, dst_pitch, rc, surf,
                                            (int64_t)cur->x, (int64_t)cur->y,
                                            0);
                    }
                }
            } else {
                fill_rect_clipped(target, dst_pitch, &clip,
                                  0, 0, (int64_t)comp->width,
                                  (int64_t)comp->height, 0xFF182028U);
                wl_list_for_each(tl, &comp->toplevels, link) {
                    if (!tl->mapped || !tl->xdg_surface
                        || !tl->xdg_surface->surface) {
                        continue;
                    }
                    WaylanddSurface* surf = tl->xdg_surface->surface;
                    if (!surf->buffer_resource) continue;
                    int focused = (comp->seat.kbd_focus == surf);
                    draw_toplevel_frame_clipped(
                        target, dst_pitch, &clip, tl, focused);
                    render_surface_tree(target, dst_pitch, &clip, surf,
                                        (int64_t)tl->x, (int64_t)tl->y, 0);
                }
            }

            if (!comp->hw_cursor_active) {
                WaylanddSurface* cursor_surf = comp->seat.cursor_surface;
                if (cursor_surf && cursor_surf->buffer_resource) {
                    int64_t cx = (int64_t)comp->seat.ptr_x
                                 - (int64_t)comp->seat.cursor_hotspot_x;
                    int64_t cy = (int64_t)comp->seat.ptr_y
                                 - (int64_t)comp->seat.cursor_hotspot_y;
                    blit_surface_clipped(target, dst_pitch, &clip,
                                         cursor_surf, cx, cy);
                } else if (!comp->seat.cursor_hidden && comp->input_count > 0) {
                    draw_cursor(target, dst_pitch, &clip,
                                comp->seat.ptr_x, comp->seat.ptr_y);
                }
            }

            waylandd_backend_flush(
                comp, (uint32_t)clip.x0, (uint32_t)clip.y0,
                (uint32_t)(clip.x1 - clip.x0), (uint32_t)(clip.y1 - clip.y0));
        }
    }

send_callbacks:
    comp->last_present_ns = waylandd_backend_monotonic_ns();
    if (!wl_list_empty(&comp->active_frame_callbacks)) {
        uint32_t now_ms = (uint32_t)(comp->last_present_ns / 1000000ULL);
        struct wl_list to_fire;
        wl_list_init(&to_fire);
        wl_list_insert_list(&to_fire, &comp->active_frame_callbacks);
        wl_list_init(&comp->active_frame_callbacks);
        WaylanddFrameCallback* cb;
        WaylanddFrameCallback* tmp;
        wl_list_for_each_safe(cb, tmp, &to_fire, comp_link) {
            wl_callback_send_done(cb->resource, now_ms);
            wl_resource_destroy(cb->resource);
        }
    }
}
