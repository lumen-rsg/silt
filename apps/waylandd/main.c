#include "waylandd.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static volatile sig_atomic_t g_running = 1;

static void waylandd_wl_log(const char* fmt, va_list ap) {
    char buf[256];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    waylandd_log(buf);
}

static void on_term_signal(int sig) {
    (void)sig;
    g_running = 0;
}

int main(void) {
    wl_log_set_handler_server(waylandd_wl_log);
    signal(SIGTERM, on_term_signal);
    signal(SIGINT, on_term_signal);
    setenv("XDG_RUNTIME_DIR", "/var/lib/wayland", 1);

    WaylanddCompositor comp = {0};
    comp.display = wl_display_create();
    if (!comp.display) return 1;
    comp.loop = wl_display_get_event_loop(comp.display);

    if (wl_display_init_shm(comp.display) < 0) return 1;
    wl_display_add_shm_format(comp.display, WL_SHM_FORMAT_ARGB8888);

    if (waylandd_backend_init(&comp) < 0
        || waylandd_compositor_init(&comp) < 0
        || waylandd_xdg_shell_init(&comp) < 0
        || waylandd_seat_init(&comp) < 0
        || waylandd_data_device_init(&comp) < 0) {
        waylandd_log("waylandd: subsystem init failed");
        return 1;
    }

    if (wl_display_add_socket(comp.display, "wayland-0") < 0) {
        char err_msg[96];
        snprintf(err_msg, sizeof(err_msg),
                 "waylandd: failed to bind wayland-0 (errno=%d)", errno);
        waylandd_log(err_msg);
        return 1;
    }

    waylandd_backend_notify_ready();
    char ready_msg[128];
    snprintf(ready_msg, sizeof(ready_msg),
             "WAYLANDD_READY: %ux%u backend=%s inputs=%u",
             comp.width, comp.height,
             comp.is_virtio_gpu ? "virtio-gpu" : "headless",
             comp.input_count);
    waylandd_log(ready_msg);

    while (g_running) {
        wl_display_flush_clients(comp.display);
        int timeout_ms = comp.input_count > 0 ? 16 : -1;
        if (wl_event_loop_dispatch(comp.loop, timeout_ms) < 0) break;
        if (comp.input_count > 0) {
            waylandd_backend_poll_inputs(&comp);
        }
        if (comp.dirty) {
            waylandd_repaint(&comp);
        }
    }

    waylandd_seat_cleanup(&comp.seat);
    waylandd_backend_cleanup(&comp);
    wl_display_destroy(comp.display);
    return 0;
}
