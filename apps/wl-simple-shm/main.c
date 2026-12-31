#include "xdg-shell-client-protocol.h"

#include <limits.h>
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
#define SHM_BUF_COUNT 2

typedef struct SimpleShmApp SimpleShmApp;

typedef struct {
    SimpleShmApp* app;
    struct wl_buffer* buffer;
    uint32_t* pixels;
    int prev_bar_x;
    int busy;
} SimpleShmBuf;

struct SimpleShmApp {
    struct wl_display* display;
    struct wl_registry* registry;
    struct wl_compositor* compositor;
    uint32_t compositor_ver;
    struct wl_shm* shm;
    struct xdg_wm_base* wm_base;
    struct wl_surface* surface;
    struct xdg_surface* xdg_surface;
    struct xdg_toplevel* xdg_toplevel;
    struct wl_callback* frame_cb;
    SimpleShmBuf bufs[SHM_BUF_COUNT];
    uint8_t* shm_base;
    size_t shm_size;
    int last_screen_bar_x;
    int waiting_buffer;
    int configured;
    int running;
    int max_frames;
    int frame_count;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void paint_quadrant_bg(uint32_t* pixels) {
    for (int y = 0; y < SHM_H / 2; y++) {
        uint32_t* row = pixels + (size_t)y * SHM_W;
        for (int x = 0; x < SHM_W / 2; x++) row[x] = 0xFFE02020U; // Red
        for (int x = SHM_W / 2; x < SHM_W; x++) row[x] = 0xFF20C020U; // Green
    }
    for (int y = SHM_H / 2; y < SHM_H; y++) {
        uint32_t* row = pixels + (size_t)y * SHM_W;
        for (int x = 0; x < SHM_W / 2; x++) row[x] = 0xFF2040E0U; // Blue
        for (int x = SHM_W / 2; x < SHM_W; x++) row[x] = 0xFFE0D020U; // Yellow
    }
}

static void restore_bar_bg(uint32_t* pixels, int bar_x) {
    int x1 = bar_x + 32;
    if (bar_x < 0) bar_x = 0;
    if (x1 > SHM_W) x1 = SHM_W;
    for (int y = SHM_H / 2 - 8; y < SHM_H / 2; y++) {
        uint32_t* row = pixels + (size_t)y * SHM_W;
        for (int x = bar_x; x < x1; x++) {
            row[x] = (x < SHM_W / 2) ? 0xFFE02020U : 0xFF20C020U;
        }
    }
    for (int y = SHM_H / 2; y < SHM_H / 2 + 8; y++) {
        uint32_t* row = pixels + (size_t)y * SHM_W;
        for (int x = bar_x; x < x1; x++) {
            row[x] = (x < SHM_W / 2) ? 0xFF2040E0U : 0xFFE0D020U;
        }
    }
}

static void paint_bar(uint32_t* pixels, int bar_x) {
    for (int y = SHM_H / 2 - 8; y < SHM_H / 2 + 8; y++) {
        uint32_t* row = pixels + (size_t)y * SHM_W;
        for (int x = bar_x; x < bar_x + 32; x++) {
            row[x] = 0xFFFFFFFFU;
        }
    }
}

static void emit_damage(SimpleShmApp* app, int x, int y, int w, int h) {
    if (app->compositor_ver >= 4U) {
        wl_surface_damage_buffer(app->surface, x, y, w, h);
    } else {
        wl_surface_damage(app->surface, x, y, w, h);
    }
}

static void commit_next_frame(SimpleShmApp* app);

static void buffer_release(void* data, struct wl_buffer* wl_buffer) {
    (void)wl_buffer;
    SimpleShmBuf* buf = (SimpleShmBuf*)data;
    buf->busy = 0;
    SimpleShmApp* app = buf->app;
    if (app && app->waiting_buffer && !app->frame_cb
        && app->running && !g_stop) {
        app->waiting_buffer = 0;
        commit_next_frame(app);
    }
}

static const struct wl_buffer_listener g_buffer_listener = {
    .release = buffer_release,
};

static void frame_done(void* data, struct wl_callback* cb, uint32_t time);

static const struct wl_callback_listener g_frame_listener = {
    .done = frame_done,
};

static SimpleShmBuf* acquire_free_buffer(SimpleShmApp* app) {
    for (int i = 0; i < SHM_BUF_COUNT; i++) {
        if (app->bufs[i].buffer && !app->bufs[i].busy) {
            return &app->bufs[i];
        }
    }
    return NULL;
}

static void commit_next_frame(SimpleShmApp* app) {
    SimpleShmBuf* buf = acquire_free_buffer(app);
    if (!buf) {
        app->waiting_buffer = 1;
        return;
    }
    int bar_x = (app->frame_count * 8) % (SHM_W - 32);
    if (buf->prev_bar_x >= 0) {
        restore_bar_bg(buf->pixels, buf->prev_bar_x);
    }
    paint_bar(buf->pixels, bar_x);
    buf->prev_bar_x = bar_x;
    buf->busy = 1;

    app->frame_cb = wl_surface_frame(app->surface);
    wl_callback_add_listener(app->frame_cb, &g_frame_listener, app);
    wl_surface_attach(app->surface, buf->buffer, 0, 0);
    if (app->frame_count == 0 || app->last_screen_bar_x < 0) {
        emit_damage(app, 0, 0, SHM_W, SHM_H);
    } else {
        int bar_y = SHM_H / 2 - 8;
        int prev_x = app->last_screen_bar_x;
        int x0 = prev_x < bar_x ? prev_x : bar_x;
        int x1 = (prev_x > bar_x ? prev_x : bar_x) + 32;
        if (x1 - x0 <= 64) {
            emit_damage(app, x0, bar_y, x1 - x0, 16);
        } else {
            emit_damage(app, prev_x, bar_y, 32, 16);
            emit_damage(app, bar_x, bar_y, 32, 16);
        }
    }
    app->last_screen_bar_x = bar_x;
    wl_surface_commit(app->surface);
    app->frame_count++;
    if (app->frame_count == 1) {
        printf("WL_SIMPLE_SHM_COMMITTED: %dx%d\n", SHM_W, SHM_H);
        fflush(stdout);
    }
}

static void frame_done(void* data, struct wl_callback* cb, uint32_t time) {
    (void)time;
    SimpleShmApp* app = (SimpleShmApp*)data;
    if (app->frame_cb == cb) app->frame_cb = NULL;
    wl_callback_destroy(cb);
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

static uint32_t min_ver(uint32_t advertised, uint32_t desired) {
    return advertised < desired ? advertised : desired;
}

static void registry_global(void* data, struct wl_registry* reg, uint32_t id,
                            const char* iface, uint32_t ver) {
    SimpleShmApp* app = (SimpleShmApp*)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = min_ver(ver, 4U);
        app->compositor_ver = v;
        app->compositor = wl_registry_bind(reg, id, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        uint32_t v = min_ver(ver, 1U);
        app->shm = wl_registry_bind(reg, id, &wl_shm_interface, v);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        uint32_t v = min_ver(ver, 1U);
        app->wm_base = wl_registry_bind(reg, id, &xdg_wm_base_interface, v);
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

    SimpleShmApp app = {
        .last_screen_bar_x = -1,
        .running = 1,
        .max_frames = 0,
    };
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

    size_t frame_bytes = (size_t)SHM_W * (size_t)SHM_H * 4U;
    app.shm_size = frame_bytes * (size_t)SHM_BUF_COUNT;
    if (app.shm_size > (size_t)INT32_MAX) return 1;

    int fd = memfd_create("wl-simple-shm", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)app.shm_size) < 0) {
        if (fd >= 0) close(fd);
        return 1;
    }
    app.shm_base = mmap(NULL, app.shm_size, PROT_READ | PROT_WRITE,
                        MAP_SHARED, fd, 0);
    if (app.shm_base == MAP_FAILED) {
        close(fd);
        return 1;
    }

    struct wl_shm_pool* pool = wl_shm_create_pool(
        app.shm, fd, (int32_t)app.shm_size);
    close(fd);
    if (!pool) {
        munmap(app.shm_base, app.shm_size);
        return 1;
    }
    for (int i = 0; i < SHM_BUF_COUNT; i++) {
        size_t off = (size_t)i * frame_bytes;
        app.bufs[i].app = &app;
        app.bufs[i].pixels = (uint32_t*)(app.shm_base + off);
        app.bufs[i].prev_bar_x = -1;
        app.bufs[i].busy = 0;
        paint_quadrant_bg(app.bufs[i].pixels);
        app.bufs[i].buffer = wl_shm_pool_create_buffer(
            pool, (int32_t)off, SHM_W, SHM_H, SHM_W * 4,
            WL_SHM_FORMAT_XRGB8888);
        if (!app.bufs[i].buffer) {
            wl_shm_pool_destroy(pool);
            for (int j = 0; j < i; j++) wl_buffer_destroy(app.bufs[j].buffer);
            munmap(app.shm_base, app.shm_size);
            return 1;
        }
        wl_buffer_add_listener(app.bufs[i].buffer, &g_buffer_listener,
                               &app.bufs[i]);
    }
    wl_shm_pool_destroy(pool);

    app.surface = wl_compositor_create_surface(app.compositor);
    app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
    xdg_surface_add_listener(app.xdg_surface, &g_xdg_surface_listener, &app);
    app.xdg_toplevel = xdg_surface_get_toplevel(app.xdg_surface);
    xdg_toplevel_add_listener(app.xdg_toplevel, &g_xdg_toplevel_listener, &app);
    xdg_toplevel_set_title(app.xdg_toplevel, "Silt Simple SHM");
    wl_surface_commit(app.surface);

    while (app.running && !g_stop && wl_display_dispatch(app.display) >= 0) {
    }

    if (app.frame_cb) wl_callback_destroy(app.frame_cb);
    for (int i = 0; i < SHM_BUF_COUNT; i++) {
        if (app.bufs[i].buffer) wl_buffer_destroy(app.bufs[i].buffer);
    }
    munmap(app.shm_base, app.shm_size);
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
