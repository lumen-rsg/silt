#include "xdg-shell-client-protocol.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#define SHM_W 320
#define SHM_H 240

typedef struct {
    struct wl_display* display;
    struct wl_registry* registry;
    struct wl_compositor* compositor;
    struct wl_shm* shm;
    struct xdg_wm_base* wm_base;
    struct wl_surface* surface;
    struct xdg_surface* xdg_surface;
    struct xdg_toplevel* xdg_toplevel;
    struct wl_buffer* buffer;
    uint32_t* pixels;
    size_t shm_size;
    int configured;
    int running;
    int max_frames;
    int frame_count;
} SimpleShmApp;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void paint_frame(SimpleShmApp* app) {
    for (int y = 0; y < SHM_H; y++) {
        uint32_t* row = app->pixels + (size_t)y * SHM_W;
        for (int x = 0; x < SHM_W; x++) {
            if (x < SHM_W / 2 && y < SHM_H / 2) {
                row[x] = 0xFFE02020U; // Red
            } else if (x >= SHM_W / 2 && y < SHM_H / 2) {
                row[x] = 0xFF20C020U; // Green
            } else if (x < SHM_W / 2 && y >= SHM_H / 2) {
                row[x] = 0xFF2040E0U; // Blue
            } else {
                row[x] = 0xFFE0D020U; // Yellow
            }
        }
    }
    int bar_x = (app->frame_count * 8) % (SHM_W - 32);
    for (int y = SHM_H / 2 - 8; y < SHM_H / 2 + 8; y++) {
        for (int x = bar_x; x < bar_x + 32; x++) {
            app->pixels[(size_t)y * SHM_W + (size_t)x] = 0xFFFFFFFFU;
        }
    }
}

static void frame_done(void* data, struct wl_callback* cb, uint32_t time);

static const struct wl_callback_listener g_frame_listener = {
    .done = frame_done,
};

static void commit_next_frame(SimpleShmApp* app) {
    paint_frame(app);
    struct wl_callback* cb = wl_surface_frame(app->surface);
    wl_callback_add_listener(cb, &g_frame_listener, app);
    wl_surface_attach(app->surface, app->buffer, 0, 0);
    wl_surface_damage_buffer(app->surface, 0, 0, SHM_W, SHM_H);
    wl_surface_commit(app->surface);
    app->frame_count++;
    if (app->frame_count == 1) {
        printf("WL_SIMPLE_SHM_COMMITTED: %dx%d\n", SHM_W, SHM_H);
        fflush(stdout);
    }
}

static void frame_done(void* data, struct wl_callback* cb, uint32_t time) {
    (void)time;
    wl_callback_destroy(cb);
    SimpleShmApp* app = (SimpleShmApp*)data;
    if (app->max_frames > 0 && app->frame_count >= app->max_frames) {
        app->running = 0;
        return;
    }
    if (app->running && !g_stop) {
        commit_next_frame(app);
    }
}

static void xdg_surface_configure(void* data, struct xdg_surface* xs,
                                  uint32_t serial) {
    SimpleShmApp* app = (SimpleShmApp*)data;
    xdg_surface_ack_configure(xs, serial);
    if (!app->configured) {
        app->configured = 1;
        commit_next_frame(app);
    }
}

static const struct xdg_surface_listener g_xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void xdg_toplevel_configure(void* data, struct xdg_toplevel* tl,
                                   int32_t w, int32_t h,
                                   struct wl_array* states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}

static void xdg_toplevel_close(void* data, struct xdg_toplevel* tl) {
    (void)tl;
    SimpleShmApp* app = (SimpleShmApp*)data;
    app->running = 0;
}

static const struct xdg_toplevel_listener g_xdg_toplevel_listener = {
    .configure = xdg_toplevel_configure,
    .close = xdg_toplevel_close,
};

static void wm_base_ping(void* data, struct xdg_wm_base* wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener g_wm_base_listener = {
    .ping = wm_base_ping,
};

static void registry_global(void* data, struct wl_registry* reg, uint32_t id,
                            const char* iface, uint32_t ver) {
    (void)ver;
    SimpleShmApp* app = (SimpleShmApp*)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        app->compositor = wl_registry_bind(reg, id, &wl_compositor_interface, 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        app->shm = wl_registry_bind(reg, id, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        app->wm_base = wl_registry_bind(reg, id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(app->wm_base, &g_wm_base_listener, app);
    }
}

static void registry_remove(void* data, struct wl_registry* reg, uint32_t id) {
    (void)data; (void)reg; (void)id;
}

static const struct wl_registry_listener g_registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

int main(int argc, char* argv[]) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    SimpleShmApp app = { .running = 1, .max_frames = 0 };
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            app.max_frames = atoi(argv[++i]);
        }
    }

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "wl-simple-shm: wl_display_connect failed\n");
        return 1;
    }
    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &g_registry_listener, &app);
    wl_display_roundtrip(app.display);

    if (!app.compositor || !app.shm || !app.wm_base) {
        fprintf(stderr, "wl-simple-shm: missing Wayland globals\n");
        return 1;
    }

    app.shm_size = (size_t)SHM_W * SHM_H * 4U;
    int fd = memfd_create("wl-simple-shm", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)app.shm_size) < 0) return 1;
    app.pixels = mmap(NULL, app.shm_size, PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    if (app.pixels == MAP_FAILED) return 1;

    struct wl_shm_pool* pool = wl_shm_create_pool(
        app.shm, fd, (int32_t)app.shm_size);
    app.buffer = wl_shm_pool_create_buffer(
        pool, 0, SHM_W, SHM_H, SHM_W * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    app.surface = wl_compositor_create_surface(app.compositor);
    app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
    xdg_surface_add_listener(app.xdg_surface, &g_xdg_surface_listener, &app);
    app.xdg_toplevel = xdg_surface_get_toplevel(app.xdg_surface);
    xdg_toplevel_add_listener(app.xdg_toplevel, &g_xdg_toplevel_listener, &app);
    xdg_toplevel_set_title(app.xdg_toplevel, "Silt Simple SHM");
    wl_surface_commit(app.surface);

    while (app.running && !g_stop && wl_display_dispatch(app.display) >= 0) {
    }

    wl_buffer_destroy(app.buffer);
    munmap(app.pixels, app.shm_size);
    xdg_toplevel_destroy(app.xdg_toplevel);
    xdg_surface_destroy(app.xdg_surface);
    wl_surface_destroy(app.surface);
    xdg_wm_base_destroy(app.wm_base);
    wl_shm_destroy(app.shm);
    wl_compositor_destroy(app.compositor);
    wl_registry_destroy(app.registry);
    wl_display_disconnect(app.display);
    return 0;
}
