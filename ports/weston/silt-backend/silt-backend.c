#include "config.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libweston/libweston.h>
#include <libweston/backend-silt.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#include "backend.h"
#include "libweston-internal.h"
#include "pixel-formats.h"
#include "pixman-renderer.h"
#include "shared/helpers.h"
#include "shared/xalloc.h"

#include "display_service.h"
#include "input_service.h"
#include "libneva.h"
#include "service.h"

#define INITD_CONTROL_READY 1U
#define SILT_MAX_INPUTS 4U
#define SILT_EV_SYN 0U
#define SILT_EV_KEY 1U
#define SILT_EV_REL 2U
#define SILT_REL_X 0U
#define SILT_REL_Y 1U
#define SILT_BTN_MOUSE 0x110U

struct silt_head {
    struct weston_head base;
};

struct silt_output {
    struct weston_output base;
    struct silt_backend *backend;
    struct weston_mode mode;
    struct wl_event_source *finish_frame_timer;
    struct weston_renderbuffer *renderbuffer;
    bool first_repaint;
};

struct silt_backend {
    struct weston_backend base;
    struct weston_compositor *compositor;
    struct weston_seat seat;
    struct wl_event_source *input_timer;
    struct wl_event_source *ready_idle;

    uint32_t display_handle;
    uint32_t display_generation;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t fb_bytes;
    uint32_t *fb_pixels;
    bool is_virtio_gpu;

    uint32_t input_handles[SILT_MAX_INPUTS];
    uint32_t input_events[SILT_MAX_INPUTS];
    uint32_t input_count;
};

static uint32_t
silt_startup_handle(const char *name, uint32_t type)
{
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK ||
        (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static void
silt_console_log(const char *msg)
{
    if (!msg)
        return;
    NevaStartupHandleV1 rec;
    uint32_t con = 1U;
    if (neva_startup_find("console", &rec) == NEVA_STATUS_OK && rec.handle)
        con = rec.handle;
    size_t len = strlen(msg);
    if (len > 0)
        (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)msg, len);
    (void)sys_rpc(con, CONSOLE_RPC_PUTC, '\n', 0);
}

static void
silt_xkb_log_fn(struct xkb_context *ctx, enum xkb_log_level level,
                const char *fmt, va_list args)
{
    char buf[256];
    (void)ctx;
    (void)level;
    vsnprintf(buf, sizeof(buf), fmt, args);
    silt_console_log(buf);
}

static struct silt_head *
to_silt_head(struct weston_head *base)
{
    if (!base || base->backend->destroy == NULL)
        return NULL;
    return container_of(base, struct silt_head, base);
}

static struct silt_output *
to_silt_output(struct weston_output *base)
{
    return container_of(base, struct silt_output, base);
}

static void
silt_notify_ready(void *data)
{
    struct silt_backend *b = data;
    char banner[128];

    b->ready_idle = NULL;
    snprintf(banner, sizeof(banner),
             "WESTON_SILT_READY: %ux%u backend=%s inputs=%u",
             b->width, b->height,
             b->is_virtio_gpu ? "virtio-gpu" : "headless",
             b->input_count);
    silt_console_log(banner);

    uint32_t control = silt_startup_handle("control",
                                           NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (control) {
        const NevaStartupInfoV1 *startup =
            (const NevaStartupInfoV1 *)(uintptr_t)USER_STARTUP_INFO_BASE;
        (void)sys_service_call(control, INITD_CONTROL_READY, startup->unit_id,
                               startup->instance_generation, 0, 0,
                               NEVA_DEADLINE_INFINITE);
    }
}

static void
silt_flush_display(struct silt_backend *b, uint32_t x, uint32_t y,
                   uint32_t w, uint32_t h)
{
    if (!b->is_virtio_gpu || !b->display_handle || w == 0 || h == 0)
        return;

    NevaDisplayFlushV1 req = {
        .magic = NEVA_DISPLAY_FLUSH_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(req),
        .x = x,
        .y = y,
        .width = w,
        .height = h,
        .generation = b->display_generation,
    };
    (void)sys_service_call(b->display_handle, DISPLAY_DRIVER_RPC_FLUSH,
                           (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req),
                           NEVA_DEADLINE_INFINITE);
}

static int
silt_input_timer_handler(void *data)
{
    struct silt_backend *b = data;
    struct timespec ts;

    weston_compositor_read_presentation_clock(b->compositor, &ts);

    for (uint32_t i = 0; i < b->input_count; i++) {
        if (b->input_events[i]) {
            if (sys_event_wait(b->input_events[i], 0, EVENT_WAIT_NONBLOCK) !=
                NEVA_STATUS_OK) {
                continue;
            }
        }
        double dx = 0.0;
        double dy = 0.0;
        bool ptr_dirty = false;

        for (;;) {
            NevaInputBatchV1 batch = { 0 };
            NevaServiceResult res = sys_service_call(
                b->input_handles[i], INPUT_DRIVER_RPC_READ_EVENTS,
                (uint64_t)(uintptr_t)&batch, 0, 0, sizeof(batch),
                NEVA_DEADLINE_INFINITE);
            if (res.status != NEVA_STATUS_OK ||
                batch.magic != NEVA_INPUT_BATCH_MAGIC) {
                break;
            }
            for (uint32_t j = 0; j < batch.count; j++) {
                uint16_t type = batch.events[j].type;
                uint16_t code = batch.events[j].code;
                int32_t value = batch.events[j].value;

                if (type == SILT_EV_KEY) {
                    if (value == 2)
                        continue;
                    if (code >= SILT_BTN_MOUSE) {
                        enum wl_pointer_button_state st = value ?
                            WL_POINTER_BUTTON_STATE_PRESSED :
                            WL_POINTER_BUTTON_STATE_RELEASED;
                        notify_button(&b->seat, &ts, (int32_t)code, st);
                        ptr_dirty = true;
                    } else {
                        enum wl_keyboard_key_state st = value ?
                            WL_KEYBOARD_KEY_STATE_PRESSED :
                            WL_KEYBOARD_KEY_STATE_RELEASED;
                        notify_key(&b->seat, &ts, code, st,
                                   STATE_UPDATE_AUTOMATIC);
                    }
                } else if (type == SILT_EV_REL) {
                    if (code == SILT_REL_X) {
                        dx += (double)value;
                        ptr_dirty = true;
                    } else if (code == SILT_REL_Y) {
                        dy += (double)value;
                        ptr_dirty = true;
                    }
                } else if (type == SILT_EV_SYN) {
                    if (dx != 0.0 || dy != 0.0) {
                        struct weston_pointer_motion_event ev = {
                            .mask = WESTON_POINTER_MOTION_REL,
                            .rel = { .x = dx, .y = dy },
                        };
                        notify_motion(&b->seat, &ts, &ev);
                        dx = 0.0;
                        dy = 0.0;
                    }
                    if (ptr_dirty) {
                        notify_pointer_frame(&b->seat);
                        ptr_dirty = false;
                    }
                }
            }
            if (!batch.has_more || batch.count == 0)
                break;
        }
        if (dx != 0.0 || dy != 0.0) {
            struct weston_pointer_motion_event ev = {
                .mask = WESTON_POINTER_MOTION_REL,
                .rel = { .x = dx, .y = dy },
            };
            notify_motion(&b->seat, &ts, &ev);
        }
        if (ptr_dirty)
            notify_pointer_frame(&b->seat);
    }

    wl_event_source_timer_update(b->input_timer, 8);
    return 1;
}

static int
silt_output_start_repaint_loop(struct weston_output *output)
{
    struct timespec ts;
    weston_compositor_read_presentation_clock(output->compositor, &ts);
    weston_output_finish_frame(output, &ts, WP_PRESENTATION_FEEDBACK_INVALID);
    return 0;
}

static int
silt_finish_frame_handler(void *data)
{
    struct silt_output *output = data;
    weston_output_finish_frame_from_timer(&output->base);
    return 1;
}

static int
silt_output_repaint(struct weston_output *output_base)
{
    struct silt_output *output = to_silt_output(output_base);
    struct silt_backend *b = output->backend;
    struct weston_compositor *ec = output->base.compositor;
    pixman_region32_t damage;

    pixman_region32_init(&damage);
    weston_output_flush_damage_for_primary_plane(output_base, &damage);
    ec->renderer->repaint_output(&output->base, &damage, output->renderbuffer);

    if (b->is_virtio_gpu) {
        if (output->first_repaint) {
            output->first_repaint = false;
            silt_flush_display(b, 0, 0, b->width, b->height);
        } else if (pixman_region32_not_empty(&damage)) {
            pixman_box32_t *ext = pixman_region32_extents(&damage);
            int32_t x1 = MAX(0, ext->x1);
            int32_t y1 = MAX(0, ext->y1);
            int32_t x2 = MIN((int32_t)b->width, ext->x2);
            int32_t y2 = MIN((int32_t)b->height, ext->y2);
            if (x2 > x1 && y2 > y1) {
                silt_flush_display(b, (uint32_t)x1, (uint32_t)y1,
                                   (uint32_t)(x2 - x1), (uint32_t)(y2 - y1));
            }
        }
    }

    pixman_region32_fini(&damage);
    wl_event_source_timer_update(output->finish_frame_timer, 16);
    return 0;
}

static int
silt_output_enable(struct weston_output *base)
{
    struct silt_output *output = to_silt_output(base);
    struct silt_backend *b = output->backend;
    const struct pixman_renderer_interface *pixman =
        b->compositor->renderer->pixman;
    struct wl_event_loop *loop =
        wl_display_get_event_loop(b->compositor->wl_display);
    const struct pixman_renderer_output_options options = {
        .use_shadow = false,
        .fb_size = {
            .width = (int)b->width,
            .height = (int)b->height,
        },
        .format = pixel_format_get_info(DRM_FORMAT_XRGB8888),
    };

    output->finish_frame_timer =
        wl_event_loop_add_timer(loop, silt_finish_frame_handler, output);
    if (!output->finish_frame_timer) {
        silt_console_log("WESTON_SILT_ERR: output_timer");
        return -1;
    }

    if (pixman->output_create(&output->base, &options) < 0) {
        silt_console_log("WESTON_SILT_ERR: pixman_output");
        goto err_timer;
    }

    if (b->fb_pixels) {
        output->renderbuffer = pixman->create_image_from_ptr(
            &output->base, options.format, (int)b->width, (int)b->height,
            b->fb_pixels, (int)b->stride);
    } else {
        output->renderbuffer = pixman->create_image(
            &output->base, options.format, (int)b->width, (int)b->height);
    }
    if (!output->renderbuffer) {
        silt_console_log("WESTON_SILT_ERR: renderbuffer");
        goto err_pixman;
    }

    output->first_repaint = true;
    return 0;

err_pixman:
    pixman->output_destroy(&output->base);
err_timer:
    wl_event_source_remove(output->finish_frame_timer);
    output->finish_frame_timer = NULL;
    return -1;
}

static int
silt_output_disable(struct weston_output *base)
{
    struct silt_output *output = to_silt_output(base);
    struct weston_renderer *renderer = output->base.compositor->renderer;

    if (!output->base.enabled)
        return 0;

    if (output->finish_frame_timer) {
        wl_event_source_remove(output->finish_frame_timer);
        output->finish_frame_timer = NULL;
    }
    if (output->renderbuffer) {
        weston_renderbuffer_unref(output->renderbuffer);
        output->renderbuffer = NULL;
    }
    renderer->pixman->output_destroy(&output->base);
    return 0;
}

static void
silt_output_destroy(struct weston_output *base)
{
    struct silt_output *output = to_silt_output(base);
    silt_output_disable(&output->base);
    weston_output_release(&output->base);
    free(output);
}

static struct weston_output *
silt_output_create(struct weston_backend *backend, const char *name)
{
    struct silt_backend *b = container_of(backend, struct silt_backend, base);
    struct silt_output *output = zalloc(sizeof *output);
    if (!output)
        return NULL;

    weston_output_init(&output->base, b->compositor, name);
    output->backend = b;

    output->mode.flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED;
    output->mode.width = (int32_t)b->width;
    output->mode.height = (int32_t)b->height;
    output->mode.refresh = 60000;
    wl_list_insert(&output->base.mode_list, &output->mode.link);
    output->base.current_mode = &output->mode;

    output->base.destroy = silt_output_destroy;
    output->base.enable = silt_output_enable;
    output->base.disable = silt_output_disable;
    output->base.start_repaint_loop = silt_output_start_repaint_loop;
    output->base.repaint = silt_output_repaint;
    output->base.attach_head = NULL;
    output->base.assign_planes = NULL;
    output->base.set_backlight = NULL;
    output->base.set_dpms = NULL;
    output->base.switch_mode = NULL;

    weston_compositor_add_pending_output(&output->base, b->compositor);
    return &output->base;
}

static void
silt_destroy(struct weston_backend *backend)
{
    struct silt_backend *b = container_of(backend, struct silt_backend, base);
    struct weston_head *base, *next;

    if (b->ready_idle)
        wl_event_source_remove(b->ready_idle);
    if (b->input_timer)
        wl_event_source_remove(b->input_timer);

    wl_list_remove(&b->base.link);

    wl_list_for_each_safe(base, next, &b->compositor->head_list,
                          compositor_link) {
        struct silt_head *head = to_silt_head(base);
        if (head && base->backend == &b->base) {
            weston_head_release(&head->base);
            free(head);
        }
    }

    weston_seat_release_pointer(&b->seat);
    weston_seat_release_keyboard(&b->seat);
    weston_seat_release(&b->seat);

    for (uint32_t i = 0; i < b->input_count; i++) {
        if (b->input_events[i])
            (void)sys_handle_close(b->input_events[i]);
    }
    if (b->fb_pixels) {
        (void)sys_munmap(b->fb_pixels, b->fb_bytes);
        b->fb_pixels = NULL;
    }

    free(b);
}

static struct silt_backend *
silt_backend_create(struct weston_compositor *compositor)
{
    struct silt_backend *b = zalloc(sizeof *b);
    struct wl_event_loop *loop;
    struct silt_head *head;

    if (!b)
        return NULL;

    b->compositor = compositor;
    wl_list_insert(&compositor->backend_list, &b->base.link);
    b->base.supported_presentation_clocks = WESTON_PRESENTATION_CLOCKS_SOFTWARE;
    b->base.destroy = silt_destroy;
    b->base.create_output = silt_output_create;

    b->display_handle = silt_startup_handle("display", 0);
    if (b->display_handle) {
        NevaDisplayInfoV1 info = { 0 };
        NevaServiceResult res = sys_service_call(
            b->display_handle, DISPLAY_DRIVER_RPC_OPEN_FB,
            (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
            NEVA_DEADLINE_INFINITE);
        if (res.status == NEVA_STATUS_OK && res.handle &&
            info.magic == NEVA_DISPLAY_INFO_MAGIC &&
            info.width > 0 && info.height > 0 && info.fb_bytes > 0) {
            void *mapped = sys_mmap(
                0, info.fb_bytes, VM_PROT_READ | VM_PROT_WRITE,
                VM_MAP_SHARED | VM_MAP_DONTFORK, res.handle, 0);
            (void)sys_handle_close(res.handle);
            if (mapped && mapped != (void *)(intptr_t)-1) {
                b->width = info.width;
                b->height = info.height;
                b->stride = info.stride;
                b->fb_bytes = info.fb_bytes;
                b->fb_pixels = (uint32_t *)mapped;
                b->display_generation = info.generation;
                b->is_virtio_gpu = true;
            }
        } else if (res.handle) {
            (void)sys_handle_close(res.handle);
        }
    }

    if (!b->is_virtio_gpu) {
        b->width = 800U;
        b->height = 600U;
        b->stride = b->width * 4U;
        b->fb_bytes = (uint64_t)b->stride * b->height;
        b->fb_pixels = NULL;
    }

    static const char *const input_names[SILT_MAX_INPUTS] = {
        "input0", "input1", "input2", "input3",
    };
    for (uint32_t i = 0; i < SILT_MAX_INPUTS; i++) {
        uint32_t h = silt_startup_handle(input_names[i], 0);
        if (!h)
            continue;
        NevaInputInfoV1 info = { 0 };
        if (sys_service_call(h, INPUT_DRIVER_RPC_QUERY,
                             (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
                             NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
            continue;
        }
        NevaServiceResult ev = sys_service_call(
            h, INPUT_DRIVER_RPC_DUP_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        b->input_handles[b->input_count] = h;
        b->input_events[b->input_count] =
            (ev.status == NEVA_STATUS_OK) ? ev.handle : NEVA_INVALID_HANDLE;
        b->input_count++;
    }

    if (weston_compositor_init_renderer(compositor, WESTON_RENDERER_PIXMAN,
                                        NULL) < 0) {
        silt_console_log("WESTON_SILT_ERR: renderer");
        goto err;
    }

    weston_seat_init(&b->seat, compositor, "default");
    if (compositor->xkb_context) {
        xkb_context_set_log_fn(compositor->xkb_context, silt_xkb_log_fn);
        xkb_context_set_log_level(compositor->xkb_context,
                                  XKB_LOG_LEVEL_ERROR);
    }
    if (weston_seat_init_keyboard(&b->seat, NULL) < 0) {
        silt_console_log("WESTON_SILT_ERR: seat_keyboard");
        goto err;
    }
    weston_seat_init_pointer(&b->seat);

    loop = wl_display_get_event_loop(compositor->wl_display);
    b->input_timer =
        wl_event_loop_add_timer(loop, silt_input_timer_handler, b);
    if (!b->input_timer) {
        silt_console_log("WESTON_SILT_ERR: input_timer");
        goto err;
    }
    wl_event_source_timer_update(b->input_timer, 8);

    head = zalloc(sizeof *head);
    if (!head) {
        silt_console_log("WESTON_SILT_ERR: head");
        goto err;
    }
    weston_head_init(&head->base, "silt-0");
    head->base.backend = &b->base;
    weston_head_set_monitor_strings(
        &head->base, "Neva", b->is_virtio_gpu ? "Virtio-GPU" : "Headless", NULL);
    weston_head_set_physical_size(&head->base, (int32_t)b->width,
                                  (int32_t)b->height);
    weston_head_set_connection_status(&head->base, true);
    weston_compositor_add_head(compositor, &head->base);

    b->ready_idle = wl_event_loop_add_idle(loop, silt_notify_ready, b);
    return b;

err:
    silt_destroy(&b->base);
    return NULL;
}

WL_EXPORT int
weston_backend_init(struct weston_compositor *compositor,
                    struct weston_backend_config *config_base)
{
    struct silt_backend *b;

    if (!config_base ||
        config_base->struct_version != WESTON_SILT_BACKEND_CONFIG_VERSION ||
        config_base->struct_size != sizeof(struct weston_silt_backend_config)) {
        weston_log("silt backend config structure is invalid\n");
        return -1;
    }

    b = silt_backend_create(compositor);
    if (!b)
        return -1;

    return 0;
}
