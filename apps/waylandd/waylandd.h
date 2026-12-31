#pragma once

#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#define WAYLANDD_EV_SYN 0x00U
#define WAYLANDD_EV_KEY 0x01U
#define WAYLANDD_EV_REL 0x02U
#define WAYLANDD_REL_X  0x00U
#define WAYLANDD_REL_Y  0x01U
#define WAYLANDD_REL_WHEEL 0x08U
#define WAYLANDD_BTN_LEFT   0x110U
#define WAYLANDD_BTN_RIGHT  0x111U
#define WAYLANDD_BTN_MIDDLE 0x112U
#define WAYLANDD_KEY_TAB    15U

#define WAYLANDD_TITLEBAR_H 24
#define WAYLANDD_BORDER_W   2
#define WAYLANDD_CLOSE_BTN_W 20
#define WAYLANDD_MAX_SURFACE_DIM 8192
#define WAYLANDD_REGION_MAX_RECTS 16
#define WAYLANDD_DAMAGE_MAX_RECTS 8
#define WAYLANDD_MAX_INPUTS 4U

#define WAYLANDD_MAX_MIME_TYPES 16U
#define WAYLANDD_MAX_MIME_LEN   128U

#define WAYLANDD_HIT_CLIENT   0
#define WAYLANDD_HIT_TITLEBAR 1
#define WAYLANDD_HIT_CLOSE    2
#define WAYLANDD_HIT_RESIZE   3

typedef struct WaylanddCompositor WaylanddCompositor;
typedef struct WaylanddSurface WaylanddSurface;
typedef struct WaylanddSubsurface WaylanddSubsurface;
typedef struct WaylanddXdgSurface WaylanddXdgSurface;
typedef struct WaylanddToplevel WaylanddToplevel;

typedef struct {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
    int valid;
} WaylanddRect;

typedef struct {
    WaylanddRect rects[WAYLANDD_REGION_MAX_RECTS];
    int count;
} WaylanddRegion;

typedef struct {
    struct wl_list link;
    struct wl_list comp_link;
    struct wl_resource* resource;
} WaylanddFrameCallback;

struct WaylanddSurface {
    WaylanddCompositor* comp;
    struct wl_resource* resource;
    struct wl_list link;

    struct wl_resource* buffer_resource;
    struct wl_listener buffer_destroy_listener;
    uint32_t buffer_format;
    struct wl_resource* pending_buffer;
    struct wl_listener pending_buffer_destroy_listener;
    int has_pending_buffer;
    int has_pending_commit;

    WaylanddRect pending_damage;
    int has_pending_damage;

    WaylanddRegion opaque_region;
    WaylanddRegion pending_opaque_region;
    int has_pending_opaque_region;
    WaylanddRegion cached_opaque_region;
    int has_cached_opaque_region;

    struct wl_list frame_callbacks;
    struct wl_list pending_frame_callbacks;

    struct wl_resource* cached_buffer;
    struct wl_listener cached_buffer_destroy_listener;
    int has_cached_buffer;
    WaylanddRect cached_damage;
    int has_cached_damage;
    struct wl_list cached_frame_callbacks;
    int has_cached_state;

    WaylanddXdgSurface* xdg_surface;
    WaylanddSubsurface* subsurface;
    struct wl_list subsurfaces_below;
    struct wl_list subsurfaces_above;
    struct wl_list pending_subsurfaces_below;
    struct wl_list pending_subsurfaces_above;
    int subsurfaces_order_dirty;
    int is_cursor;

    int width;
    int height;
};

struct WaylanddSubsurface {
    WaylanddCompositor* comp;
    WaylanddSurface* surface;
    WaylanddSurface* parent;
    struct wl_resource* resource;
    struct wl_list current_link;
    struct wl_list pending_link;
    int32_t x;
    int32_t y;
    int32_t pending_x;
    int32_t pending_y;
    int has_pending_pos;
    int sync;
    int current_mapped;
    int current_above;
    int pending_above;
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
    WaylanddCompositor* comp;
    WaylanddXdgSurface* xdg_surface;
    struct wl_resource* resource;
    struct wl_list link;
    int x;
    int y;
    int width;
    int height;
    int min_width;
    int min_height;
    int max_width;
    int max_height;
    int maximized;
    int saved_x;
    int saved_y;
    int saved_width;
    int saved_height;
    int mapped;
    char title[64];
    char app_id[64];
};

typedef enum {
    WAYLANDD_GRAB_NONE = 0,
    WAYLANDD_GRAB_MOVE = 1,
    WAYLANDD_GRAB_RESIZE = 2,
} WaylanddGrabKind;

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

    WaylanddSurface* cursor_surface;
    int32_t cursor_hotspot_x;
    int32_t cursor_hotspot_y;
    int cursor_hidden;

    WaylanddGrabKind grab_kind;
    WaylanddToplevel* grab_toplevel;
    uint32_t grab_edges;
    int32_t grab_start_ptr_x;
    int32_t grab_start_ptr_y;
    int32_t grab_orig_x;
    int32_t grab_orig_y;
    int32_t grab_orig_w;
    int32_t grab_orig_h;
    int32_t last_resize_w;
    int32_t last_resize_h;
    uint32_t last_btn_serial;
    int left_btn_down;
} WaylanddSeat;

typedef struct {
    WaylanddCompositor* comp;
    struct wl_list device_resources;
    struct wl_list offers;
    struct wl_resource* selection_source;
    struct wl_listener selection_source_destroy_listener;
    struct wl_resource* drag_source;
    struct wl_listener drag_source_destroy_listener;
} WaylanddDataMgr;

#define WAYLANDD_MAX_WAIT_HANDLES (WAYLANDD_MAX_INPUTS + 1U)

struct WaylanddCompositor {
    struct wl_display* display;
    struct wl_event_loop* loop;
    uid_t owner_uid;
    struct wl_listener client_created_listener;

    uint32_t display_handle;
    uint32_t display_generation;
    uint32_t input_handles[WAYLANDD_MAX_INPUTS];
    uint32_t input_events[WAYLANDD_MAX_INPUTS];
    uint32_t input_count;
    uint32_t system_handle;

    int input_pipe_r;
    int input_pipe_w;
    struct wl_event_source* input_fd_source;
    uint32_t input_stop_event;
    uint32_t input_stop;
    int input_thread_started;
    pthread_t input_thread;
    uint32_t input_wait_handles[WAYLANDD_MAX_WAIT_HANDLES];
    uint32_t input_wait_bits[WAYLANDD_MAX_WAIT_HANDLES];
    uint32_t input_wait_count;
    uint32_t input_event_mask;
    uint32_t input_ready_mask;
    uint32_t input_wake_pending;

    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t fb_bytes;
    uint32_t* fb_pixels;
    uint32_t* cursor_pixels;
    uint64_t cursor_bytes;
    int hw_cursor_supported;
    int hw_cursor_active;
    int fb_is_vmo;
    int is_virtio_gpu;
    int dirty;
    int full_damage;
    WaylanddRegion damage;

    struct wl_event_source* repaint_timer;
    uint64_t last_present_ns;
    int repaint_scheduled;
    struct wl_list active_frame_callbacks;

    struct wl_list surfaces;
    struct wl_list toplevels;
    struct wl_list output_resources;
    uint32_t next_window_idx;

    WaylanddSeat seat;
    WaylanddDataMgr data_mgr;
};

int waylandd_backend_init(WaylanddCompositor* comp);
int waylandd_backend_start_input_wakeup(WaylanddCompositor* comp);
void waylandd_backend_notify_ready(void);
void waylandd_log(const char* msg);
uint32_t waylandd_backend_uptime_ms(WaylanddCompositor* comp);
uint64_t waylandd_backend_monotonic_ns(void);
void waylandd_backend_flush(WaylanddCompositor* comp, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h);
int waylandd_backend_update_cursor(WaylanddCompositor* comp, int enable,
                                   int update_image, int32_t x, int32_t y,
                                   uint32_t hot_x, uint32_t hot_y);
void waylandd_backend_poll_inputs(WaylanddCompositor* comp);
void waylandd_backend_poll_inputs_mask(WaylanddCompositor* comp, uint32_t mask,
                                       int skip_event_check);
void waylandd_backend_cleanup(WaylanddCompositor* comp);

int waylandd_compositor_init(WaylanddCompositor* comp);
void waylandd_compositor_cleanup(WaylanddCompositor* comp);
void waylandd_damage_rect(WaylanddCompositor* comp, int32_t x, int32_t y,
                          int32_t w, int32_t h);
void waylandd_damage_rect64(WaylanddCompositor* comp, int64_t x, int64_t y,
                            int64_t w, int64_t h);
void waylandd_damage_full(WaylanddCompositor* comp);
void waylandd_damage_toplevel(WaylanddCompositor* comp,
                              const WaylanddToplevel* tl);
void waylandd_damage_toplevel_chrome(WaylanddCompositor* comp,
                                     const WaylanddToplevel* tl);
void waylandd_maybe_repaint(WaylanddCompositor* comp);
void waylandd_repaint(WaylanddCompositor* comp);

int waylandd_xdg_shell_init(WaylanddCompositor* comp);
void waylandd_focus_toplevel(WaylanddCompositor* comp, WaylanddToplevel* tl);
void waylandd_focus_topmost_toplevel(WaylanddCompositor* comp,
                                     WaylanddToplevel* exclude);
void waylandd_cycle_toplevel_focus(WaylanddCompositor* comp);
void waylandd_toplevel_send_configure(WaylanddToplevel* tl, int32_t width,
                                      int32_t height, int resizing);
void waylandd_toplevel_request_close(WaylanddToplevel* tl);
WaylanddToplevel* waylandd_toplevel_at(WaylanddCompositor* comp,
                                       int32_t x, int32_t y);
WaylanddToplevel* waylandd_toplevel_frame_at(WaylanddCompositor* comp,
                                             int32_t x, int32_t y,
                                             int* hit_region,
                                             uint32_t* resize_edges);

int waylandd_seat_init(WaylanddCompositor* comp);
void waylandd_seat_set_kbd_focus(WaylanddSeat* seat, WaylanddSurface* surface);
void waylandd_seat_damage_cursor_at(WaylanddSeat* seat,
                                    int32_t px, int32_t py);
void waylandd_seat_damage_cursor(WaylanddSeat* seat);
void waylandd_seat_sync_hw_cursor(WaylanddSeat* seat, int update_image);
void waylandd_seat_reset_cursor(WaylanddSeat* seat);
void waylandd_seat_cancel_grab(WaylanddSeat* seat, WaylanddToplevel* tl);
void waylandd_seat_start_move(WaylanddSeat* seat, WaylanddToplevel* tl);
void waylandd_seat_start_resize(WaylanddSeat* seat, WaylanddToplevel* tl,
                                uint32_t edges);
void waylandd_seat_handle_event(WaylanddSeat* seat, uint16_t type,
                                uint16_t code, int32_t value,
                                uint32_t time_ms);
void waylandd_seat_handle_rel_motion(WaylanddSeat* seat, int32_t dx,
                                     int32_t dy, uint32_t time_ms);
void waylandd_seat_cleanup(WaylanddSeat* seat);

int waylandd_data_device_init(WaylanddCompositor* comp);
void waylandd_data_device_send_selection_to_client(WaylanddDataMgr* mgr,
                                                   struct wl_client* client);
void waylandd_data_device_cleanup(WaylanddDataMgr* mgr);
