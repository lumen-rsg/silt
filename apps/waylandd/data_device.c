#include "waylandd.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    WaylanddDataMgr* mgr;
    struct wl_resource* resource;
    char mime_types[WAYLANDD_MAX_MIME_TYPES][WAYLANDD_MAX_MIME_LEN];
    uint32_t mime_count;
    uint32_t dnd_actions;
} WaylanddDataSource;

typedef struct {
    WaylanddDataMgr* mgr;
    struct wl_resource* resource;
    WaylanddDataSource* source;
    struct wl_listener source_destroy_listener;
    struct wl_list link;
} WaylanddDataOffer;

static void clear_source_listener(struct wl_resource** ref,
                                  struct wl_listener* listener) {
    if (*ref) {
        wl_list_remove(&listener->link);
        *ref = NULL;
    }
}

static void on_offer_source_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    WaylanddDataOffer* offer = wl_container_of(
        listener, offer, source_destroy_listener);
    offer->source = NULL;
}

static void data_offer_accept(struct wl_client* client,
                              struct wl_resource* resource,
                              uint32_t serial, const char* mime_type) {
    (void)client; (void)serial;
    WaylanddDataOffer* offer = wl_resource_get_user_data(resource);
    if (offer && offer->source && offer->source->resource) {
        wl_data_source_send_target(offer->source->resource, mime_type);
    }
}

static void data_offer_receive(struct wl_client* client,
                               struct wl_resource* resource,
                               const char* mime_type, int32_t fd) {
    (void)client;
    WaylanddDataOffer* offer = wl_resource_get_user_data(resource);
    if (offer && offer->source && offer->source->resource && mime_type) {
        wl_data_source_send_send(offer->source->resource, mime_type, fd);
    }
    close(fd);
}

static void data_offer_destroy_req(struct wl_client* client,
                                   struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void data_offer_finish(struct wl_client* client,
                              struct wl_resource* resource) {
    (void)client; (void)resource;
}

static void data_offer_set_actions(struct wl_client* client,
                                   struct wl_resource* resource,
                                   uint32_t dnd_actions,
                                   uint32_t preferred_action) {
    (void)client; (void)resource;
    (void)dnd_actions; (void)preferred_action;
}

static const struct wl_data_offer_interface g_data_offer_impl = {
    .accept = data_offer_accept,
    .receive = data_offer_receive,
    .destroy = data_offer_destroy_req,
    .finish = data_offer_finish,
    .set_actions = data_offer_set_actions,
};

static void data_offer_destroy_resource(struct wl_resource* resource) {
    WaylanddDataOffer* offer = wl_resource_get_user_data(resource);
    if (!offer) return;
    wl_resource_set_user_data(resource, NULL);
    if (offer->source) {
        wl_list_remove(&offer->source_destroy_listener.link);
        offer->source = NULL;
    }
    wl_list_remove(&offer->link);
    free(offer);
}

static void send_selection_to_device(WaylanddDataMgr* mgr,
                                     struct wl_resource* dev_res) {
    if (!mgr || !dev_res) return;
    if (!mgr->selection_source) {
        wl_data_device_send_selection(dev_res, NULL);
        return;
    }
    WaylanddDataSource* src = wl_resource_get_user_data(mgr->selection_source);
    if (!src) {
        wl_data_device_send_selection(dev_res, NULL);
        return;
    }

    struct wl_client* target_client = wl_resource_get_client(dev_res);
    struct wl_resource* offer_res = wl_resource_create(
        target_client, &wl_data_offer_interface,
        wl_resource_get_version(dev_res), 0);
    if (!offer_res) {
        wl_client_post_no_memory(target_client);
        return;
    }
    WaylanddDataOffer* offer = calloc(1U, sizeof(*offer));
    if (!offer) {
        wl_resource_destroy(offer_res);
        wl_client_post_no_memory(target_client);
        return;
    }
    offer->mgr = mgr;
    offer->resource = offer_res;
    offer->source = src;
    offer->source_destroy_listener.notify = on_offer_source_destroy;
    wl_resource_add_destroy_listener(
        mgr->selection_source, &offer->source_destroy_listener);
    wl_list_insert(mgr->offers.prev, &offer->link);
    wl_resource_set_implementation(
        offer_res, &g_data_offer_impl, offer, data_offer_destroy_resource);

    wl_data_device_send_data_offer(dev_res, offer_res);
    for (uint32_t i = 0; i < src->mime_count; i++) {
        wl_data_offer_send_offer(offer_res, src->mime_types[i]);
    }
    wl_data_device_send_selection(dev_res, offer_res);
}

void waylandd_data_device_send_selection_to_client(WaylanddDataMgr* mgr,
                                                   struct wl_client* client) {
    if (!mgr || !client) return;
    struct wl_resource* dev_res;
    wl_resource_for_each(dev_res, &mgr->device_resources) {
        if (wl_resource_get_client(dev_res) == client) {
            send_selection_to_device(mgr, dev_res);
        }
    }
}

static void on_selection_source_destroy(struct wl_listener* listener,
                                        void* data) {
    (void)data;
    WaylanddDataMgr* mgr = wl_container_of(
        listener, mgr, selection_source_destroy_listener);
    mgr->selection_source = NULL;
    if (mgr->comp && mgr->comp->seat.kbd_focus) {
        struct wl_client* focused =
            wl_resource_get_client(mgr->comp->seat.kbd_focus->resource);
        waylandd_data_device_send_selection_to_client(mgr, focused);
    }
}

static void on_drag_source_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    WaylanddDataMgr* mgr = wl_container_of(
        listener, mgr, drag_source_destroy_listener);
    mgr->drag_source = NULL;
}

static void data_source_offer(struct wl_client* client,
                              struct wl_resource* resource,
                              const char* mime_type) {
    (void)client;
    WaylanddDataSource* src = wl_resource_get_user_data(resource);
    if (!src || !mime_type || mime_type[0] == '\0') return;
    for (uint32_t i = 0; i < src->mime_count; i++) {
        if (strcmp(src->mime_types[i], mime_type) == 0) return;
    }
    if (src->mime_count >= WAYLANDD_MAX_MIME_TYPES) return;
    size_t len = strlen(mime_type);
    if (len >= WAYLANDD_MAX_MIME_LEN) {
        len = WAYLANDD_MAX_MIME_LEN - 1U;
    }
    memcpy(src->mime_types[src->mime_count], mime_type, len);
    src->mime_types[src->mime_count][len] = '\0';
    src->mime_count++;
}

static void data_source_destroy_req(struct wl_client* client,
                                    struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void data_source_set_actions(struct wl_client* client,
                                    struct wl_resource* resource,
                                    uint32_t dnd_actions) {
    (void)client;
    WaylanddDataSource* src = wl_resource_get_user_data(resource);
    if (src) src->dnd_actions = dnd_actions;
}

static const struct wl_data_source_interface g_data_source_impl = {
    .offer = data_source_offer,
    .destroy = data_source_destroy_req,
    .set_actions = data_source_set_actions,
};

static void data_source_destroy_resource(struct wl_resource* resource) {
    WaylanddDataSource* src = wl_resource_get_user_data(resource);
    if (!src) return;
    wl_resource_set_user_data(resource, NULL);
    free(src);
}

static void data_device_start_drag(struct wl_client* client,
                                   struct wl_resource* resource,
                                   struct wl_resource* source,
                                   struct wl_resource* origin,
                                   struct wl_resource* icon,
                                   uint32_t serial) {
    (void)client; (void)origin; (void)icon; (void)serial;
    WaylanddDataMgr* mgr = wl_resource_get_user_data(resource);
    if (!mgr) return;
    clear_source_listener(&mgr->drag_source, &mgr->drag_source_destroy_listener);
    if (source) {
        mgr->drag_source = source;
        mgr->drag_source_destroy_listener.notify = on_drag_source_destroy;
        wl_resource_add_destroy_listener(
            source, &mgr->drag_source_destroy_listener);
        // DnD drop targets are not yet supported; cancel cleanly and clear ref.
        wl_data_source_send_cancelled(source);
        clear_source_listener(&mgr->drag_source,
                              &mgr->drag_source_destroy_listener);
    }
}

static void data_device_set_selection(struct wl_client* client,
                                      struct wl_resource* resource,
                                      struct wl_resource* source,
                                      uint32_t serial) {
    (void)serial;
    WaylanddDataMgr* mgr = wl_resource_get_user_data(resource);
    if (!mgr || !mgr->comp) return;

    struct wl_client* focused_client = mgr->comp->seat.kbd_focus
        ? wl_resource_get_client(mgr->comp->seat.kbd_focus->resource)
        : NULL;
    if (source != NULL && focused_client != client) {
        // Prevent unfocused background clients from hijacking clipboard.
        wl_data_source_send_cancelled(source);
        return;
    }
    if (source == NULL && mgr->selection_source
        && wl_resource_get_client(mgr->selection_source) != client
        && focused_client != client) {
        return;
    }

    if (mgr->selection_source == source) return;
    if (mgr->selection_source) {
        struct wl_resource* old = mgr->selection_source;
        clear_source_listener(&mgr->selection_source,
                              &mgr->selection_source_destroy_listener);
        wl_data_source_send_cancelled(old);
    }
    if (source) {
        mgr->selection_source = source;
        mgr->selection_source_destroy_listener.notify =
            on_selection_source_destroy;
        wl_resource_add_destroy_listener(
            source, &mgr->selection_source_destroy_listener);
    }
    if (focused_client) {
        waylandd_data_device_send_selection_to_client(mgr, focused_client);
    }
}

static void data_device_release(struct wl_client* client,
                                struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_data_device_interface g_data_device_impl = {
    .start_drag = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release = data_device_release,
};

static void mgr_create_data_source(struct wl_client* client,
                                   struct wl_resource* resource, uint32_t id) {
    WaylanddDataMgr* mgr = wl_resource_get_user_data(resource);
    struct wl_resource* res = wl_resource_create(
        client, &wl_data_source_interface,
        wl_resource_get_version(resource), id);
    if (!res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    WaylanddDataSource* src = calloc(1U, sizeof(*src));
    if (!src) {
        wl_resource_destroy(res);
        wl_resource_post_no_memory(resource);
        return;
    }
    src->mgr = mgr;
    src->resource = res;
    wl_resource_set_implementation(
        res, &g_data_source_impl, src, data_source_destroy_resource);
}

static void data_device_destroy_res(struct wl_resource* resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void mgr_get_data_device(struct wl_client* client,
                                struct wl_resource* resource, uint32_t id,
                                struct wl_resource* seat) {
    (void)seat;
    WaylanddDataMgr* mgr = wl_resource_get_user_data(resource);
    struct wl_resource* res = wl_resource_create(
        client, &wl_data_device_interface,
        wl_resource_get_version(resource), id);
    if (!res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_list_insert(mgr->device_resources.prev, wl_resource_get_link(res));
    wl_resource_set_implementation(
        res, &g_data_device_impl, mgr, data_device_destroy_res);

    if (mgr->comp && mgr->comp->seat.kbd_focus
        && wl_resource_get_client(mgr->comp->seat.kbd_focus->resource) == client
        && mgr->selection_source) {
        send_selection_to_device(mgr, res);
    }
}

static const struct wl_data_device_manager_interface g_data_mgr_impl = {
    .create_data_source = mgr_create_data_source,
    .get_data_device = mgr_get_data_device,
};

static void bind_data_mgr(struct wl_client* client, void* data,
                          uint32_t version, uint32_t id) {
    WaylanddCompositor* comp = (WaylanddCompositor*)data;
    uint32_t v = version < 3U ? version : 3U;
    struct wl_resource* res = wl_resource_create(
        client, &wl_data_device_manager_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &g_data_mgr_impl, &comp->data_mgr,
                                   NULL);
}

int waylandd_data_device_init(WaylanddCompositor* comp) {
    comp->data_mgr.comp = comp;
    comp->data_mgr.selection_source = NULL;
    comp->data_mgr.drag_source = NULL;
    wl_list_init(&comp->data_mgr.device_resources);
    wl_list_init(&comp->data_mgr.offers);
    if (!wl_global_create(comp->display, &wl_data_device_manager_interface, 3,
                          comp, bind_data_mgr)) {
        return -1;
    }
    return 0;
}

void waylandd_data_device_cleanup(WaylanddDataMgr* mgr) {
    if (!mgr) return;
    clear_source_listener(&mgr->selection_source,
                          &mgr->selection_source_destroy_listener);
    clear_source_listener(&mgr->drag_source,
                          &mgr->drag_source_destroy_listener);
}
