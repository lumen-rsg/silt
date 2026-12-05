#include "waylandd.h"

#include <unistd.h>

static void data_source_offer(struct wl_client* client,
                              struct wl_resource* resource,
                              const char* mime_type) {
    (void)client; (void)resource; (void)mime_type;
}

static void data_source_destroy(struct wl_client* client,
                                struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void data_source_set_actions(struct wl_client* client,
                                    struct wl_resource* resource,
                                    uint32_t dnd_actions) {
    (void)client; (void)resource; (void)dnd_actions;
}

static const struct wl_data_source_interface g_data_source_impl = {
    .offer = data_source_offer,
    .destroy = data_source_destroy,
    .set_actions = data_source_set_actions,
};

static void data_device_start_drag(struct wl_client* client,
                                   struct wl_resource* resource,
                                   struct wl_resource* source,
                                   struct wl_resource* origin,
                                   struct wl_resource* icon,
                                   uint32_t serial) {
    (void)client; (void)resource; (void)source;
    (void)origin; (void)icon; (void)serial;
}

static void data_device_set_selection(struct wl_client* client,
                                      struct wl_resource* resource,
                                      struct wl_resource* source,
                                      uint32_t serial) {
    (void)client; (void)serial;
    WaylanddDataMgr* mgr = wl_resource_get_user_data(resource);
    mgr->selection_source = source;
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
    struct wl_resource* res = wl_resource_create(
        client, &wl_data_source_interface,
        wl_resource_get_version(resource), id);
    if (!res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_resource_set_implementation(res, &g_data_source_impl, NULL, NULL);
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
    wl_list_init(&comp->data_mgr.device_resources);
    if (!wl_global_create(comp->display, &wl_data_device_manager_interface, 3,
                          comp, bind_data_mgr)) {
        return -1;
    }
    return 0;
}
