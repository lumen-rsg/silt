#pragma once

#include <stdint.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#define WAYLANDD_EV_KEY 0x01U
#define WAYLANDD_EV_REL 0x02U
#define WAYLANDD_REL_X  0x00U
#define WAYLANDD_REL_Y  0x01U
#define WAYLANDD_REL_WHEEL 0x08U
#define WAYLANDD_BTN_LEFT   0x110U
#define WAYLANDD_BTN_RIGHT  0x111U
#define WAYLANDD_BTN_MIDDLE 0x112U

#define WAYLANDD_TITLEBAR_H 24
#define WAYLANDD_BORDER_W   2

typedef struct WaylanddCompositor WaylanddCompositor;
typedef struct WaylanddSurface WaylanddSurface;
typedef struct WaylanddXdgSurface WaylanddXdgSurface;
typedef struct WaylanddToplevel WaylanddToplevel;

typedef struct {
    struct wl_list link;
    struct wl_resource* resource;
} WaylanddFrameCallback;

struct WaylanddSurface {
    WaylanddCompositor* comp;
    struct wl_resource* resource;
    struct wl_list link;

    struct wl_resource* buffer_resource;
    struct wl_listener buffer_destroy_listener;
    struct wl_resource* pending_buffer;
    struct wl_listener pending_buffer_destroy_listener;
    int has_pending_buffer;
    int has_pending_commit;

    struct wl_list frame_callbacks;
    struct wl_list pending_frame_callbacks;

    WaylanddXdgSurface* xdg_surface;
    int width;
    int height;
};

struct WaylanddXdgSurface {
    WaylanddCompositor* comp;
    WaylanddSurface* surface;
    struct wl_resource* resource;
    WaylanddToplevel* toplevel;
    int configured;
    int acked;
    uint32_t last_configure_serial;
};

struct WaylanddToplevel {
    WaylanddXdgSurface* xdg_surface;
    struct wl_resource* resource;
    struct wl_list link;
    int x;
    int y;
    int width;
    int height;
    int mapped;
    char title[64];
    char app_id[64];
};

typedef struct {
    WaylanddCompositor* comp;
    struct xkb_context* xkb_ctx;
    struct xkb_keymap* xkb_keymap;
    struct xkb_state* xkb_state;
    int keymap_fd;
    uint32_t keymap_size;

    struct wl_list seat_resources;
    struct wl_list keyboard_resources;
    struct wl_list pointer_resources;

    WaylanddSurface* kbd_focus;
    WaylanddSurface* ptr_focus;
    int32_t ptr_x;
    int32_t ptr_y;
} WaylanddSeat;

typedef struct {
    WaylanddCompositor* comp;
    struct wl_list device_resources;
    struct wl_resource* selection_source;
} WaylanddDataMgr;

struct WaylanddCompositor {
    struct wl_display* display;
    struct wl_event_loop* loop;

    uint32_t display_handle;
    uint32_t display_generation;
    uint32_t input_handles[4];
    uint32_t input_events[4];
    uint32_t input_count;
    uint32_t system_handle;

    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t fb_bytes;
    uint32_t* fb_pixels;
    int fb_is_vmo;
    int is_virtio_gpu;
    int dirty;

    struct wl_list surfaces;
    struct wl_list toplevels;
    struct wl_list output_resources;
    uint32_t next_window_idx;

    WaylanddSeat seat;
    WaylanddDataMgr data_mgr;
};

int waylandd_backend_init(WaylanddCompositor* comp);
void waylandd_backend_notify_ready(void);
void waylandd_log(const char* msg);
uint32_t waylandd_backend_uptime_ms(WaylanddCompositor* comp);
void waylandd_backend_flush(WaylanddCompositor* comp, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h);
void waylandd_backend_poll_inputs(WaylanddCompositor* comp);
void waylandd_backend_cleanup(WaylanddCompositor* comp);

int waylandd_compositor_init(WaylanddCompositor* comp);
void waylandd_repaint(WaylanddCompositor* comp);

int waylandd_xdg_shell_init(WaylanddCompositor* comp);
void waylandd_focus_toplevel(WaylanddCompositor* comp, WaylanddToplevel* tl);
WaylanddToplevel* waylandd_toplevel_at(WaylanddCompositor* comp,
                                       int32_t x, int32_t y);

int waylandd_seat_init(WaylanddCompositor* comp);
void waylandd_seat_set_kbd_focus(WaylanddSeat* seat, WaylanddSurface* surface);
void waylandd_seat_handle_event(WaylanddSeat* seat, uint16_t type,
                                uint16_t code, int32_t value);
void waylandd_seat_cleanup(WaylanddSeat* seat);

int waylandd_data_device_init(WaylanddCompositor* comp);
