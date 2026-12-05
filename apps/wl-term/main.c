#include "font8x16.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define TERM_COLS 80
#define TERM_ROWS 25
#define CELL_W    8
#define CELL_H    16
#define WIN_W     (TERM_COLS * CELL_W)
#define WIN_H     (TERM_ROWS * CELL_H)

typedef struct {
    struct wl_display* display;
    struct wl_registry* registry;
    struct wl_compositor* compositor;
    struct wl_shm* shm;
    struct xdg_wm_base* wm_base;
    struct wl_seat* seat;
    struct wl_keyboard* keyboard;
    struct wl_surface* surface;
    struct xdg_surface* xdg_surface;
    struct xdg_toplevel* xdg_toplevel;
    struct wl_buffer* buffer;
    uint32_t* pixels;
    size_t shm_size;

    struct xkb_context* xkb_ctx;
    struct xkb_keymap* xkb_keymap;
    struct xkb_state* xkb_state;

    int pty_master;
    pid_t child_pid;

    char cells[TERM_ROWS][TERM_COLS];
    int cursor_row;
    int cursor_col;
    int in_esc;
    int in_csi;

    int configured;
    int dirty;
    int running;
    int ready_printed;
} WlTermApp;

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void term_clear_row(WlTermApp* app, int row) {
    memset(app->cells[row], ' ', TERM_COLS);
}

static void term_scroll(WlTermApp* app) {
    memmove(app->cells[0], app->cells[1], (TERM_ROWS - 1) * TERM_COLS);
    term_clear_row(app, TERM_ROWS - 1);
}

static void term_put_char(WlTermApp* app, unsigned char ch) {
    if (app->in_esc) {
        if (app->in_csi) {
            if (ch >= 0x40 && ch <= 0x7E) {
                app->in_esc = 0;
                app->in_csi = 0;
            }
            return;
        }
        if (ch == '[') {
            app->in_csi = 1;
            return;
        }
        app->in_esc = 0;
        return;
    }
    if (ch == 0x1BU) {
        app->in_esc = 1;
        app->in_csi = 0;
        return;
    }
    if (ch == '\r') {
        app->cursor_col = 0;
        return;
    }
    if (ch == '\n') {
        app->cursor_row++;
        if (app->cursor_row >= TERM_ROWS) {
            term_scroll(app);
            app->cursor_row = TERM_ROWS - 1;
        }
        return;
    }
    if (ch == '\b' || ch == 0x7FU) {
        if (app->cursor_col > 0) {
            app->cursor_col--;
            app->cells[app->cursor_row][app->cursor_col] = ' ';
        }
        return;
    }
    if (ch == '\t') {
        int next = (app->cursor_col + 8) & ~7;
        app->cursor_col = next < TERM_COLS ? next : TERM_COLS - 1;
        return;
    }
    if (ch >= 32U && ch < 127U) {
        app->cells[app->cursor_row][app->cursor_col++] = (char)ch;
        if (app->cursor_col >= TERM_COLS) {
            app->cursor_col = 0;
            app->cursor_row++;
            if (app->cursor_row >= TERM_ROWS) {
                term_scroll(app);
                app->cursor_row = TERM_ROWS - 1;
            }
        }
    }
}

static void render_term(WlTermApp* app) {
    if (!app->configured || !app->dirty) return;
    app->dirty = 0;

    uint32_t bg = 0xFF10141AU;
    uint32_t fg = 0xFFE2E8F0U;
    uint32_t cur_bg = 0xFF4C8EDAU;

    for (int r = 0; r < TERM_ROWS; r++) {
        for (int c = 0; c < TERM_COLS; c++) {
            unsigned char ch = (unsigned char)app->cells[r][c];
            if (ch < 32U || ch > 126U) ch = ' ';
            const uint8_t* glyph = g_font8x16[ch - 32U];
            int is_cursor = (r == app->cursor_row && c == app->cursor_col);
            uint32_t cell_bg = is_cursor ? cur_bg : bg;
            uint32_t cell_fg = is_cursor ? 0xFF10141AU : fg;
            for (int py = 0; py < CELL_H; py++) {
                uint32_t* dst = app->pixels
                    + (size_t)(r * CELL_H + py) * WIN_W + (size_t)(c * CELL_W);
                uint8_t bits = glyph[py];
                for (int px = 0; px < CELL_W; px++) {
                    dst[px] = (bits & (0x80U >> px)) ? cell_fg : cell_bg;
                }
            }
        }
    }

    wl_surface_attach(app->surface, app->buffer, 0, 0);
    wl_surface_damage_buffer(app->surface, 0, 0, WIN_W, WIN_H);
    wl_surface_commit(app->surface);
    if (!app->ready_printed) {
        app->ready_printed = 1;
        printf("WL_TERM_READY: %dx%d\n", WIN_W, WIN_H);
        fflush(stdout);
    }
}

static void kbd_keymap(void* data, struct wl_keyboard* kbd, uint32_t format,
                       int32_t fd, uint32_t size) {
    (void)kbd;
    WlTermApp* app = (WlTermApp*)data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    char* map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;

    if (app->xkb_state) xkb_state_unref(app->xkb_state);
    if (app->xkb_keymap) xkb_keymap_unref(app->xkb_keymap);
    app->xkb_keymap = xkb_keymap_new_from_string(
        app->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (app->xkb_keymap) {
        app->xkb_state = xkb_state_new(app->xkb_keymap);
    }
}

static void kbd_enter(void* data, struct wl_keyboard* kbd, uint32_t serial,
                      struct wl_surface* surf, struct wl_array* keys) {
    (void)data; (void)kbd; (void)serial; (void)surf; (void)keys;
}

static void kbd_leave(void* data, struct wl_keyboard* kbd, uint32_t serial,
                      struct wl_surface* surf) {
    (void)data; (void)kbd; (void)serial; (void)surf;
}

static void kbd_key(void* data, struct wl_keyboard* kbd, uint32_t serial,
                    uint32_t time, uint32_t key, uint32_t state) {
    (void)kbd; (void)serial; (void)time;
    WlTermApp* app = (WlTermApp*)data;
    if (!app->xkb_state || state != WL_KEYBOARD_KEY_STATE_PRESSED) return;

    xkb_keycode_t kc = (xkb_keycode_t)(key + 8U);
    xkb_keysym_t sym = xkb_state_key_get_one_sym(app->xkb_state, kc);

    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        (void)write(app->pty_master, "\r", 1);
        return;
    }
    if (sym == XKB_KEY_BackSpace) {
        char bs = 0x7F;
        (void)write(app->pty_master, &bs, 1);
        return;
    }
    if (sym == XKB_KEY_Tab) {
        (void)write(app->pty_master, "\t", 1);
        return;
    }
    char buf[16];
    int n = xkb_state_key_get_utf8(app->xkb_state, kc, buf, sizeof(buf));
    if (n > 0) {
        (void)write(app->pty_master, buf, (size_t)n);
    }
}

static void kbd_modifiers(void* data, struct wl_keyboard* kbd, uint32_t serial,
                          uint32_t dep, uint32_t lat, uint32_t lock,
                          uint32_t group) {
    (void)kbd; (void)serial;
    WlTermApp* app = (WlTermApp*)data;
    if (app->xkb_state) {
        xkb_state_update_mask(app->xkb_state, dep, lat, lock, 0, 0, group);
    }
}

static void kbd_repeat_info(void* data, struct wl_keyboard* kbd,
                            int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener g_kbd_listener = {
    .keymap = kbd_keymap,
    .enter = kbd_enter,
    .leave = kbd_leave,
    .key = kbd_key,
    .modifiers = kbd_modifiers,
    .repeat_info = kbd_repeat_info,
};

static void seat_caps(void* data, struct wl_seat* seat, uint32_t caps) {
    WlTermApp* app = (WlTermApp*)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app->keyboard) {
        app->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(app->keyboard, &g_kbd_listener, app);
    }
}

static void seat_name(void* data, struct wl_seat* seat, const char* name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void xdg_surface_configure(void* data, struct xdg_surface* xs,
                                  uint32_t serial) {
    WlTermApp* app = (WlTermApp*)data;
    xdg_surface_ack_configure(xs, serial);
    if (!app->configured) {
        app->configured = 1;
        app->dirty = 1;
        render_term(app);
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
    WlTermApp* app = (WlTermApp*)data;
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
    WlTermApp* app = (WlTermApp*)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        app->compositor = wl_registry_bind(reg, id, &wl_compositor_interface, 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        app->shm = wl_registry_bind(reg, id, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        app->wm_base = wl_registry_bind(reg, id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(app->wm_base, &g_wm_base_listener, app);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        app->seat = wl_registry_bind(reg, id, &wl_seat_interface, 5);
        wl_seat_add_listener(app->seat, &g_seat_listener, app);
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
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    WlTermApp app = { .pty_master = -1, .child_pid = -1, .running = 1 };
    for (int r = 0; r < TERM_ROWS; r++) term_clear_row(&app, r);

    app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
    if (!app.xkb_ctx) return 1;

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "wl-term: wl_display_connect failed\n");
        return 1;
    }
    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &g_registry_listener, &app);
    wl_display_roundtrip(app.display);
    wl_display_roundtrip(app.display);

    if (!app.compositor || !app.shm || !app.wm_base) {
        fprintf(stderr, "wl-term: missing Wayland globals\n");
        return 1;
    }

    int master = -1;
    int slave = -1;
    if (openpty(&master, &slave, NULL, NULL, NULL) < 0) {
        perror("wl-term: openpty");
        return 1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("wl-term: fork");
        return 1;
    }
    if (pid == 0) {
        close(master);
        setsid();
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > 2) close(slave);
        if (argc > 1) {
            execvp(argv[1], &argv[1]);
        } else {
            char* const sh_argv[] = {"/bin/sh", NULL};
            execv("/bin/sh", sh_argv);
        }
        _exit(127);
    }
    close(slave);
    app.pty_master = master;
    app.child_pid = pid;

    app.shm_size = (size_t)WIN_W * WIN_H * 4U;
    int fd = memfd_create("wl-term", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)app.shm_size) < 0) return 1;
    app.pixels = mmap(NULL, app.shm_size, PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
    if (app.pixels == MAP_FAILED) return 1;

    struct wl_shm_pool* pool = wl_shm_create_pool(
        app.shm, fd, (int32_t)app.shm_size);
    app.buffer = wl_shm_pool_create_buffer(
        pool, 0, WIN_W, WIN_H, WIN_W * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    app.surface = wl_compositor_create_surface(app.compositor);
    app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
    xdg_surface_add_listener(app.xdg_surface, &g_xdg_surface_listener, &app);
    app.xdg_toplevel = xdg_surface_get_toplevel(app.xdg_surface);
    xdg_toplevel_add_listener(app.xdg_toplevel, &g_xdg_toplevel_listener, &app);
    xdg_toplevel_set_title(app.xdg_toplevel, "Silt Terminal");
    wl_surface_commit(app.surface);

    int wl_fd = wl_display_get_fd(app.display);
    while (app.running && !g_stop) {
        while (wl_display_prepare_read(app.display) != 0) {
            if (wl_display_dispatch_pending(app.display) < 0) {
                app.running = 0;
                break;
            }
        }
        if (!app.running) break;
        if (wl_display_flush(app.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(app.display);
            break;
        }

        struct pollfd pfds[2] = {
            { .fd = wl_fd, .events = POLLIN },
            { .fd = app.pty_master, .events = POLLIN },
        };
        int pr = poll(pfds, 2, 100);
        if (pr < 0) {
            wl_display_cancel_read(app.display);
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            (void)wl_display_read_events(app.display);
            if (wl_display_dispatch_pending(app.display) < 0) break;
        } else {
            wl_display_cancel_read(app.display);
        }
        if (pfds[1].revents & POLLIN) {
            char buf[512];
            ssize_t n = read(app.pty_master, buf, sizeof(buf));
            if (n > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    term_put_char(&app, (unsigned char)buf[i]);
                }
                app.dirty = 1;
            } else if (n == 0) {
                break;
            }
        }
        if (pfds[1].revents & POLLHUP) {
            break;
        }
        render_term(&app);
    }

    if (app.pty_master >= 0) close(app.pty_master);
    if (app.child_pid > 0) (void)waitpid(app.child_pid, NULL, WNOHANG);
    if (app.keyboard) wl_keyboard_destroy(app.keyboard);
    if (app.seat) wl_seat_destroy(app.seat);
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
    if (app.xkb_state) xkb_state_unref(app.xkb_state);
    if (app.xkb_keymap) xkb_keymap_unref(app.xkb_keymap);
    xkb_context_unref(app.xkb_ctx);
    return 0;
}
