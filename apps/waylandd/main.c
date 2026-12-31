#include "waylandd.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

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

static bool waylandd_client_authorized(const WaylanddCompositor* comp,
                                       const struct wl_client* client) {
    if (!comp || !client) return false;

    int fd = wl_client_get_fd((struct wl_client*)client);
    if (fd < 0) return false;

    struct ucred cred = { 0 };
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0
        || len != sizeof(cred)) {
        return false;
    }
    return cred.uid == comp->owner_uid || cred.uid == 0;
}

static bool waylandd_global_filter(const struct wl_client* client,
                                   const struct wl_global* global,
                                   void* data) {
    (void)global;
    const WaylanddCompositor* comp = (const WaylanddCompositor*)data;
    if (!comp || !client) return false;
    uid_t uid = (uid_t)-1;
    wl_client_get_credentials((struct wl_client*)client, NULL, &uid, NULL);
    return uid == comp->owner_uid || uid == 0;
}

static void on_client_created(struct wl_listener* listener, void* data) {
    WaylanddCompositor* comp = wl_container_of(
        listener, comp, client_created_listener);
    struct wl_client* client = (struct wl_client*)data;
    if (!waylandd_client_authorized(comp, client)) {
        pid_t pid = 0;
        uid_t uid = (uid_t)-1;
        gid_t gid = (gid_t)-1;
        wl_client_get_credentials(client, &pid, &uid, &gid);
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "waylandd: rejecting unauthorized client pid=%ld uid=%lu",
                 (long)pid, (unsigned long)uid);
        waylandd_log(msg);
        wl_client_post_implementation_error(
            client, "unauthorized client credentials");
    }
}

int main(void) {
    wl_log_set_handler_server(waylandd_wl_log);
    signal(SIGTERM, on_term_signal);
    signal(SIGINT, on_term_signal);

    const char* runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (!runtime_dir || runtime_dir[0] == '\0') {
        runtime_dir = "/var/lib/wayland";
        setenv("XDG_RUNTIME_DIR", runtime_dir, 1);
    }
    (void)mkdir(runtime_dir, 0700);
    (void)chmod(runtime_dir, 0700);

    WaylanddCompositor comp = {0};
    comp.owner_uid = geteuid();
    comp.input_pipe_r = -1;
    comp.input_pipe_w = -1;

    comp.display = wl_display_create();
    if (!comp.display) return 1;
    comp.loop = wl_display_get_event_loop(comp.display);

    wl_display_set_global_filter(comp.display, waylandd_global_filter, &comp);
    comp.client_created_listener.notify = on_client_created;
    wl_display_add_client_created_listener(
        comp.display, &comp.client_created_listener);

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

    (void)waylandd_backend_start_input_wakeup(&comp);

    mode_t old_umask = umask(0077);
    int sock_rc = wl_display_add_socket(comp.display, "wayland-0");
    (void)umask(old_umask);
    if (sock_rc < 0) {
        char err_msg[96];
        snprintf(err_msg, sizeof(err_msg),
                 "waylandd: failed to bind wayland-0 (errno=%d)", errno);
        waylandd_log(err_msg);
        waylandd_data_device_cleanup(&comp.data_mgr);
        waylandd_seat_cleanup(&comp.seat);
        waylandd_compositor_cleanup(&comp);
        waylandd_backend_cleanup(&comp);
        wl_display_destroy(comp.display);
        return 1;
    }
    char sock_path[256];
    int sn = snprintf(sock_path, sizeof(sock_path), "%s/wayland-0",
                      runtime_dir);
    if (sn > 0 && (size_t)sn < sizeof(sock_path)) {
        (void)chmod(sock_path, 0600);
    }

    waylandd_backend_notify_ready();
    char ready_msg[128];
    snprintf(ready_msg, sizeof(ready_msg),
             "WAYLANDD_READY: %ux%u backend=%s inputs=%u",
             comp.width, comp.height,
             comp.is_virtio_gpu ? "virtio-gpu" : "headless",
             comp.input_count);
    waylandd_log(ready_msg);

    uint32_t all_inputs_mask = (comp.input_count >= 32U)
        ? 0xFFFFFFFFU : ((1U << comp.input_count) - 1U);
    while (g_running) {
        wl_display_flush_clients(comp.display);
        int need_poll = ((all_inputs_mask & ~comp.input_event_mask) != 0U);
        int timeout_ms = need_poll ? 16 : -1;
        if (wl_event_loop_dispatch(comp.loop, timeout_ms) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (need_poll) {
            waylandd_backend_poll_inputs_mask(
                &comp, all_inputs_mask & ~comp.input_event_mask, 0);
        }
        // Flush pending input/configure events to clients before any blocking
        // VirtioGPU flush so clients can process input concurrently.
        wl_display_flush_clients(comp.display);
        if (comp.dirty) {
            waylandd_maybe_repaint(&comp);
        }
    }

    waylandd_data_device_cleanup(&comp.data_mgr);
    waylandd_seat_cleanup(&comp.seat);
    waylandd_compositor_cleanup(&comp);
    waylandd_backend_cleanup(&comp);
    wl_display_destroy(comp.display);
    return 0;
}
