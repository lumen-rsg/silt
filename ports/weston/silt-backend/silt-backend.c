#include "config.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <libweston/libweston.h>
#include <libweston/backend-silt.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#include "backend.h"
#include "libweston-internal.h"
#include "pixel-formats.h"
#include "pixman-renderer.h"
#include "shared/helpers.h"
#include "shared/timespec-util.h"
#include "shared/xalloc.h"

#include "display_service.h"
#include "input_service.h"
#include "libneva.h"
#include "service.h"

#define INITD_CONTROL_READY 1U
#define SILT_MAX_INPUTS 4U
#define SILT_MAX_WAIT_HANDLES (SILT_MAX_INPUTS + 2U)
#define SILT_WAKE_DISPLAY_BIT (1U << 31)
#define SILT_SYS_EVENT_WAIT_ANY_EX 82ULL

static inline NevaStatus
silt_event_wait_any_ex(const uint32_t *handles, uint32_t count,
                       uint64_t deadline_ns, uint32_t flags,
                       uint64_t signal_epoch,
                       uint32_t *ready_index_out, uint64_t *ready_mask_out)
{
#ifdef SYS_EVENT_WAIT_ANY_EX
    return sys_event_wait_any_ex(handles, count, deadline_ns, flags,
                                 signal_epoch, ready_index_out, ready_mask_out);
#else
    NevaArchSyscallRet5 ret;
    neva_arch_syscall_ret5(SILT_SYS_EVENT_WAIT_ANY_EX,
                           (uint64_t)(uintptr_t)handles, (uint64_t)count,
                           deadline_ns, (uint64_t)flags, signal_epoch, &ret);
    if (ready_index_out)
        *ready_index_out = (uint32_t)ret.r1;
    if (ready_mask_out)
        *ready_mask_out = ret.r2;
    return (NevaStatus)(int64_t)ret.r0;
#endif
}
#define SILT_EV_SYN 0U
#define SILT_EV_KEY 1U
#define SILT_EV_REL 2U
#define SILT_EV_ABS 3U
#define SILT_REL_X 0U
#define SILT_REL_Y 1U
#define SILT_REL_HWHEEL 6U
#define SILT_REL_WHEEL 8U
#define SILT_ABS_X 0U
#define SILT_ABS_Y 1U
#define SILT_ABS_MAX 32767.0
#define SILT_BTN_MOUSE 0x110U
#define SILT_BTN_MOUSE_MAX 0x117U

struct silt_head {
    struct weston_head base;
};

struct silt_output {
    struct weston_output base;
    struct silt_backend *backend;
    struct wl_event_source *finish_frame_timer;
    struct wl_event_source *finish_frame_idle;
    struct weston_renderbuffer *renderbuffer;
    bool first_repaint;
};

struct silt_backend {
    struct weston_backend base;
    struct weston_compositor *compositor;
    struct weston_seat seat;
    struct silt_output *output;
    struct wl_event_source *input_timer;
    struct wl_event_source *input_fd_source;
    struct wl_event_source *ready_idle;

    int input_efd;
    uint32_t input_stop_event;
    pthread_mutex_t wake_lock;
    pthread_t input_thread;
    bool input_thread_started;
    uint32_t wait_handles[SILT_MAX_WAIT_HANDLES];
    uint32_t wait_bits[SILT_MAX_WAIT_HANDLES];
    uint32_t wait_count;
    uint32_t input_event_mask;
    uint32_t input_ready_mask;
    uint32_t wake_pending;
    volatile uint32_t input_stop;

    uint32_t display_handle;
    uint32_t display_event;
    uint32_t display_generation;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t fb_bytes;
    uint32_t *fb_pixels;
    bool is_virtio_gpu;
    bool had_client_frame;
    bool resize_in_progress;

    uint32_t input_handles[SILT_MAX_INPUTS];
    uint32_t input_events[SILT_MAX_INPUTS];
    uint32_t input_count;

    double abs_x;
    double abs_y;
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
silt_console_log_tag(const char *tag, const char *msg)
{
    if (!msg)
        return;
    static uint32_t cached_con = 0U;
    uint32_t con = __atomic_load_n(&cached_con, __ATOMIC_ACQUIRE);
    if (!con) {
        NevaStartupHandleV1 rec;
        con = 1U;
        if (neva_startup_find("console", &rec) == NEVA_STATUS_OK && rec.handle)
            con = rec.handle;
        __atomic_store_n(&cached_con, con, __ATOMIC_RELEASE);
    }
    char line[384];
    int n = snprintf(line, sizeof(line), "%s%s\n", tag ? tag : "", msg);
    if (n <= 0)
        return;
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1U;
    line[len] = '\0';
    (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)line, len);
}

static void
silt_console_log(const char *msg)
{
    silt_console_log_tag("[\033[1;31m ERR! \033[0m]  ::  ", msg);
}

static void
silt_xkb_log_fn(struct xkb_context *ctx, enum xkb_log_level level,
                const char *fmt, va_list args)
{
    char buf[256];
    (void)ctx;
    (void)level;
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n <= 0)
        return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1U;
    while (len > 0 && (buf[len - 1U] == '\n' || buf[len - 1U] == '\r'))
        len--;
    buf[len] = '\0';
    if (len > 0)
        silt_console_log_tag("[\033[1;33m WARN \033[0m]  ::  ", buf);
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
silt_write_active_display(struct silt_backend *b)
{
    if (b->is_virtio_gpu) {
        FILE *f = fopen("/var/lib/wayland/display-active", "w");
        if (f) {
            fprintf(f, "%ux%u\n", b->width, b->height);
            fclose(f);
        }
    } else {
        (void)unlink("/var/lib/wayland/display-active");
    }
}

static void
silt_notify_ready(void *data)
{
    struct silt_backend *b = data;
    char banner[128];

    b->ready_idle = NULL;
    silt_write_active_display(b);

    uint32_t control = silt_startup_handle("control",
                                           NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (control) {
        const NevaStartupInfoV1 *startup =
            (const NevaStartupInfoV1 *)(uintptr_t)USER_STARTUP_INFO_BASE;
        (void)sys_service_call(control, INITD_CONTROL_READY, startup->unit_id,
                               startup->instance_generation, 0, 0,
                               NEVA_DEADLINE_INFINITE);
    }

    snprintf(banner, sizeof(banner),
             "WESTON_SILT_READY: %ux%u backend=%s inputs=%u",
             b->width, b->height,
             b->is_virtio_gpu ? "virtio-gpu" : "headless",
             b->input_count);
    silt_console_log_tag("[\033[1;32m  OK  \033[0m]  ::  ", banner);
}

static void
silt_handle_display_resize(struct silt_backend *b)
{
    if (!b || !b->is_virtio_gpu || !b->display_handle || b->resize_in_progress)
        return;

    b->resize_in_progress = true;

    NevaDisplayModesetV1 mode_req = {
        .magic = NEVA_DISPLAY_MODESET_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(mode_req),
        .width = 0U,
        .height = 0U,
        .flags = 0U,
        .expected_generation = 0U,
    };
    NevaServiceResult mres = sys_service_call(
        b->display_handle, DISPLAY_DRIVER_RPC_MODESET,
        (uint64_t)(uintptr_t)&mode_req, 0, 0, sizeof(mode_req),
        NEVA_DEADLINE_INFINITE);
    if (mres.status != NEVA_STATUS_OK) {
        b->resize_in_progress = false;
        return;
    }

    NevaDisplayInfoV1 info = { 0 };
    NevaServiceResult ores = sys_service_call(
        b->display_handle, DISPLAY_DRIVER_RPC_OPEN_FB,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE);
    if (ores.status != NEVA_STATUS_OK || !ores.handle ||
        info.magic != NEVA_DISPLAY_INFO_MAGIC ||
        info.width == 0U || info.height == 0U || info.fb_bytes == 0U) {
        if (ores.handle)
            (void)sys_handle_close(ores.handle);
        b->resize_in_progress = false;
        return;
    }

    void *mapped = sys_mmap(
        0, info.fb_bytes, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_SHARED | VM_MAP_DONTFORK, ores.handle, 0);
    (void)sys_handle_close(ores.handle);
    if (!mapped || mapped == (void *)(intptr_t)-1) {
        b->resize_in_progress = false;
        return;
    }

    uint32_t *old_pixels = b->fb_pixels;
    uint64_t old_bytes = b->fb_bytes;

    b->width = info.width;
    b->height = info.height;
    b->stride = info.stride;
    b->fb_bytes = info.fb_bytes;
    b->fb_pixels = (uint32_t *)mapped;
    b->display_generation = info.generation;

    if (b->abs_x >= (double)b->width)
        b->abs_x = (double)(b->width - 1U);
    if (b->abs_y >= (double)b->height)
        b->abs_y = (double)(b->height - 1U);

    silt_write_active_display(b);

    char rbuf[96];
    snprintf(rbuf, sizeof(rbuf), "WESTON_SILT_RESIZE: %ux%u",
             b->width, b->height);
    silt_console_log_tag("[\033[1;36m INFO \033[0m]  ::  ", rbuf);

    if (b->output && b->output->base.enabled) {
        struct weston_mode new_mode = {
            .flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
            .width = (int32_t)b->width,
            .height = (int32_t)b->height,
            .refresh = 60000,
        };
        (void)weston_output_mode_set_native(&b->output->base, &new_mode, 1);
    }

    if (old_pixels)
        (void)sys_munmap(old_pixels, old_bytes);

    b->resize_in_progress = false;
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
    NevaServiceResult res = sys_service_call(
        b->display_handle, DISPLAY_DRIVER_RPC_FLUSH,
        (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req),
        NEVA_DEADLINE_INFINITE);
    if (res.status == NEVA_STATUS_STALE ||
        res.status == NEVA_STATUS_INVALID_ARGUMENT) {
        silt_handle_display_resize(b);
    }
}

static void
silt_flush_pointer_motion(struct silt_backend *b, const struct timespec *ts,
                          double *dx, double *dy, bool *abs_dirty)
{
    if (*abs_dirty) {
        double max_x = b->width > 0 ? (double)(b->width - 1U) : 0.0;
        double max_y = b->height > 0 ? (double)(b->height - 1U) : 0.0;
        if (b->abs_x < 0.0)
            b->abs_x = 0.0;
        else if (b->abs_x > max_x)
            b->abs_x = max_x;
        if (b->abs_y < 0.0)
            b->abs_y = 0.0;
        else if (b->abs_y > max_y)
            b->abs_y = max_y;

        struct weston_coord_global pos = {
            .c = weston_coord(b->abs_x, b->abs_y),
        };
        notify_motion_absolute(&b->seat, ts, pos);
        *abs_dirty = false;
    }
    if (*dx != 0.0 || *dy != 0.0) {
        struct weston_pointer_motion_event ev = {
            .mask = WESTON_POINTER_MOTION_REL,
            .rel = { .x = *dx, .y = *dy },
        };
        notify_motion(&b->seat, ts, &ev);
        *dx = 0.0;
        *dy = 0.0;
    }
}

static bool
silt_drain_inputs(struct silt_backend *b, uint32_t device_mask,
                  bool skip_event_check)
{
    struct timespec ts;
    bool had_events = false;

    if (device_mask == 0U || b->input_count == 0U)
        return false;

    weston_compositor_read_presentation_clock(b->compositor, &ts);

    for (uint32_t i = 0; i < b->input_count; i++) {
        if ((device_mask & (1U << i)) == 0U)
            continue;
        if (!skip_event_check && b->input_events[i]) {
            if (sys_event_wait(b->input_events[i], 0, EVENT_WAIT_NONBLOCK) !=
                NEVA_STATUS_OK) {
                continue;
            }
        }
        double dx = 0.0;
        double dy = 0.0;
        bool abs_dirty = false;
        bool ptr_dirty = false;

        for (;;) {
            NevaInputBatchV1 batch;
            batch.magic = 0U;
            batch.count = 0U;
            batch.has_more = 0U;
            NevaServiceResult res = sys_service_call(
                b->input_handles[i], INPUT_DRIVER_RPC_READ_EVENTS,
                (uint64_t)(uintptr_t)&batch, 0, 0, sizeof(batch),
                NEVA_DEADLINE_INFINITE);
            if (res.status != NEVA_STATUS_OK ||
                batch.magic != NEVA_INPUT_BATCH_MAGIC ||
                batch.count > NEVA_INPUT_BATCH_MAX) {
                break;
            }
            if (batch.count > 0)
                had_events = true;
            for (uint32_t j = 0; j < batch.count; j++) {
                uint16_t type = batch.events[j].type;
                uint16_t code = batch.events[j].code;
                int32_t value = batch.events[j].value;

                if (type == SILT_EV_KEY) {
                    if (value == 2)
                        continue;
                    if (code >= SILT_BTN_MOUSE && code <= SILT_BTN_MOUSE_MAX) {
                        silt_flush_pointer_motion(b, &ts, &dx, &dy, &abs_dirty);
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
                    } else if (code == SILT_REL_WHEEL ||
                               code == SILT_REL_HWHEEL) {
                        silt_flush_pointer_motion(b, &ts, &dx, &dy, &abs_dirty);
                        notify_axis_source(&b->seat,
                                           WL_POINTER_AXIS_SOURCE_WHEEL);
                        struct weston_pointer_axis_event axis_ev = {
                            .axis = (code == SILT_REL_WHEEL) ?
                                WL_POINTER_AXIS_VERTICAL_SCROLL :
                                WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                            .value = (double)(-value) * 15.0,
                            .has_discrete = true,
                            .discrete = -value,
                        };
                        notify_axis(&b->seat, &ts, &axis_ev);
                        ptr_dirty = true;
                    }
                } else if (type == SILT_EV_ABS) {
                    if (code == SILT_ABS_X) {
                        b->abs_x = ((double)value * (double)b->width) /
                                   SILT_ABS_MAX;
                        abs_dirty = true;
                        ptr_dirty = true;
                    } else if (code == SILT_ABS_Y) {
                        b->abs_y = ((double)value * (double)b->height) /
                                   SILT_ABS_MAX;
                        abs_dirty = true;
                        ptr_dirty = true;
                    }
                } else if (type == SILT_EV_SYN) {
                    silt_flush_pointer_motion(b, &ts, &dx, &dy, &abs_dirty);
                    if (ptr_dirty) {
                        notify_pointer_frame(&b->seat);
                        ptr_dirty = false;
                    }
                }
            }
            if (!batch.has_more || batch.count == 0)
                break;
        }
        silt_flush_pointer_motion(b, &ts, &dx, &dy, &abs_dirty);
        if (ptr_dirty)
            notify_pointer_frame(&b->seat);
    }

    return had_events;
}

static int
silt_input_timer_handler(void *data)
{
    struct silt_backend *b = data;
    uint32_t all_mask = (b->input_count >= 32U) ? 0xFFFFFFFFU
                                                : ((1U << b->input_count) - 1U);
    uint32_t poll_mask = all_mask & ~b->input_event_mask;
    if (poll_mask == 0U)
        return 1;
    bool had_events = silt_drain_inputs(b, poll_mask, false);

    wl_event_source_timer_update(b->input_timer, had_events ? 8 : 16);
    return 1;
}

/* Single event-multiplexer thread using SYS_EVENT_WAIT_ANY_EX (NV-H17 / SILT-H45):
 * wakes with the exact ready index/bitmask so only the woken input driver (or
 * display resize event) is serviced, with zero broadcast IPC and one 64 KiB stack. */
static void *
silt_event_waiter_main(void *arg)
{
    struct silt_backend *b = arg;
    const uint32_t *handles = b->wait_handles;
    const uint32_t *bits_map = b->wait_bits;
    uint32_t count = b->wait_count;
    bool use_ex = true;

    while (!__atomic_load_n(&b->input_stop, __ATOMIC_ACQUIRE)) {
        uint32_t ready_idx = UINT32_MAX;
        uint64_t ready_mask = 0ULL;
        NevaStatus st;

        if (use_ex) {
            st = silt_event_wait_any_ex(handles, count,
                                        NEVA_DEADLINE_INFINITE, 0U, 0ULL,
                                        &ready_idx, &ready_mask);
            if (st == NEVA_STATUS_NOT_SUPPORTED) {
                use_ex = false;
                continue;
            }
        } else {
            st = sys_event_wait_any(handles, count, NEVA_DEADLINE_INFINITE, 0U);
            if (st == NEVA_STATUS_OK)
                ready_mask = ((1ULL << count) - 1ULL) & ~1ULL;
        }

        if (__atomic_load_n(&b->input_stop, __ATOMIC_ACQUIRE))
            break;

        if (st == NEVA_STATUS_OK) {
            if (ready_mask == 0ULL && ready_idx < count)
                ready_mask = (1ULL << ready_idx);
            if (ready_mask & 1ULL)
                break;

            uint32_t bits = 0U;
            for (uint32_t k = 1U; k < count; k++) {
                if ((ready_mask & (1ULL << k)) == 0ULL)
                    continue;
                bits |= bits_map[k];
                if (use_ex && k != ready_idx)
                    (void)sys_event_wait(handles[k], 0ULL, EVENT_WAIT_NONBLOCK);
            }
            if (bits == 0U) {
                /* Defensive fallback if wake raced with counter drain */
                for (uint32_t k = 1U; k < count; k++)
                    bits |= bits_map[k];
            }
            if (bits != 0U) {
                pthread_mutex_lock(&b->wake_lock);
                b->input_ready_mask |= bits;
                bool need_write = (b->wake_pending == 0U);
                b->wake_pending = 1U;
                pthread_mutex_unlock(&b->wake_lock);
                if (need_write) {
                    uint64_t one = 1;
                    (void)write(b->input_efd, &one, sizeof(one));
                }
            }
        } else if (st != NEVA_STATUS_INTERRUPTED &&
                   st != NEVA_STATUS_WOULD_BLOCK) {
            break;
        }
    }

    return NULL;
}

static int
silt_input_fd_handler(int fd, uint32_t mask, void *data)
{
    struct silt_backend *b = data;
    uint64_t val = 0;
    (void)mask;

    (void)read(fd, &val, sizeof(val));
    pthread_mutex_lock(&b->wake_lock);
    b->wake_pending = 0U;
    uint32_t ready = b->input_ready_mask;
    b->input_ready_mask = 0U;
    pthread_mutex_unlock(&b->wake_lock);
    if (ready & SILT_WAKE_DISPLAY_BIT)
        silt_handle_display_resize(b);
    uint32_t input_mask = ready & ((1U << SILT_MAX_INPUTS) - 1U);
    if (input_mask != 0U)
        (void)silt_drain_inputs(b, input_mask, true);
    return 0;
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

static void
silt_finish_frame_idle_cb(void *data)
{
    struct silt_output *output = data;
    output->finish_frame_idle = NULL;
    weston_output_finish_frame_from_timer(&output->base);
}

static void
silt_schedule_finish_frame(struct silt_output *output)
{
    struct weston_compositor *ec = output->base.compositor;
    struct timespec now;
    struct timespec target;
    uint32_t refresh = output->base.current_mode
        ? output->base.current_mode->refresh : 60000U;
    int64_t refresh_nsec = refresh ? millihz_to_nsec(refresh) : 16666667;

    weston_compositor_read_presentation_clock(ec, &now);
    timespec_add_nsec(&target, &output->base.frame_time, refresh_nsec);
    int64_t rem_nsec = timespec_sub_to_nsec(&target, &now);

    if (rem_nsec < 1000000) {
        wl_event_source_timer_update(output->finish_frame_timer, 0);
        if (!output->finish_frame_idle) {
            struct wl_event_loop *loop =
                wl_display_get_event_loop(ec->wl_display);
            output->finish_frame_idle =
                wl_event_loop_add_idle(loop, silt_finish_frame_idle_cb, output);
        }
        if (output->finish_frame_idle)
            return;
        wl_event_source_timer_update(output->finish_frame_timer, 1);
        return;
    }

    if (output->finish_frame_idle) {
        wl_event_source_remove(output->finish_frame_idle);
        output->finish_frame_idle = NULL;
    }
    int delay_ms = (int)(rem_nsec / 1000000);
    int max_ms = (int)(refresh_nsec / 1000000) + 1;
    if (delay_ms < 1)
        delay_ms = 1;
    if (delay_ms > max_ms)
        delay_ms = max_ms;
    wl_event_source_timer_update(output->finish_frame_timer, delay_ms);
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
    if (b->is_virtio_gpu && !b->had_client_frame) {
        bool has_client = false;
        struct weston_view *view;
        wl_list_for_each(view, &ec->view_list, link) {
            struct weston_surface *surf = view->surface;
            if (!surf || !surf->is_mapped)
                continue;
            if (surf->role_name &&
                (strcmp(surf->role_name, "kiosk-shell-background") == 0 ||
                 strcmp(surf->role_name, "wl_pointer-cursor") == 0)) {
                continue;
            }
            has_client = true;
            break;
        }
        if (!has_client) {
            pixman_region32_fini(&damage);
            silt_schedule_finish_frame(output);
            return 0;
        }
        b->had_client_frame = true;
        output->first_repaint = true;
    }
    ec->renderer->repaint_output(&output->base, &damage, output->renderbuffer);

    if (b->is_virtio_gpu) {
        if (output->first_repaint) {
            output->first_repaint = false;
            silt_flush_display(b, 0, 0, b->width, b->height);
        } else if (pixman_region32_not_empty(&damage)) {
            int nrects = 0;
            pixman_box32_t *rects = pixman_region32_rectangles(&damage, &nrects);
            pixman_box32_t *ext = pixman_region32_extents(&damage);
            int32_t ex1 = MAX(0, ext->x1);
            int32_t ey1 = MAX(0, ext->y1);
            int32_t ex2 = MIN((int32_t)b->width, ext->x2);
            int32_t ey2 = MIN((int32_t)b->height, ext->y2);
            if (ex2 > ex1 && ey2 > ey1) {
                uint64_t ext_area =
                    (uint64_t)(ex2 - ex1) * (uint64_t)(ey2 - ey1);
                bool flush_individual = false;
                if (nrects > 1 && nrects <= 4 && rects) {
                    uint64_t sum_area = 0;
                    for (int i = 0; i < nrects; i++) {
                        int32_t rx1 = MAX(0, rects[i].x1);
                        int32_t ry1 = MAX(0, rects[i].y1);
                        int32_t rx2 = MIN((int32_t)b->width, rects[i].x2);
                        int32_t ry2 = MIN((int32_t)b->height, rects[i].y2);
                        if (rx2 > rx1 && ry2 > ry1) {
                            sum_area += (uint64_t)(rx2 - rx1) *
                                        (uint64_t)(ry2 - ry1);
                        }
                    }
                    if (sum_area > 0 && sum_area * 2ULL < ext_area)
                        flush_individual = true;
                }
                if (flush_individual) {
                    uint32_t gen_before = b->display_generation;
                    for (int i = 0; i < nrects; i++) {
                        int32_t rx1 = MAX(0, rects[i].x1);
                        int32_t ry1 = MAX(0, rects[i].y1);
                        int32_t rx2 = MIN((int32_t)b->width, rects[i].x2);
                        int32_t ry2 = MIN((int32_t)b->height, rects[i].y2);
                        if (rx2 > rx1 && ry2 > ry1) {
                            silt_flush_display(b, (uint32_t)rx1, (uint32_t)ry1,
                                               (uint32_t)(rx2 - rx1),
                                               (uint32_t)(ry2 - ry1));
                            if (b->display_generation != gen_before)
                                break;
                        }
                    }
                } else {
                    silt_flush_display(b, (uint32_t)ex1, (uint32_t)ey1,
                                       (uint32_t)(ex2 - ex1),
                                       (uint32_t)(ey2 - ey1));
                }
            }
        }
    }

    pixman_region32_fini(&damage);
    silt_schedule_finish_frame(output);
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

    if (output->finish_frame_idle) {
        wl_event_source_remove(output->finish_frame_idle);
        output->finish_frame_idle = NULL;
    }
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

static int
silt_output_switch_mode(struct weston_output *base,
                        struct weston_mode *target_mode)
{
    struct silt_output *output = to_silt_output(base);
    struct silt_backend *b = output->backend;
    const struct pixman_renderer_interface *pixman =
        b->compositor->renderer->pixman;
    const struct pixel_format_info *fmt =
        pixel_format_get_info(DRM_FORMAT_XRGB8888);
    struct weston_size fb_size = {
        .width = target_mode->width,
        .height = target_mode->height,
    };

    weston_output_set_single_mode(base, target_mode);

    if (output->renderbuffer) {
        weston_renderbuffer_unref(output->renderbuffer);
        output->renderbuffer = NULL;
    }

    weston_renderer_resize_output(base, &fb_size, NULL);

    if (b->fb_pixels) {
        output->renderbuffer = pixman->create_image_from_ptr(
            base, fmt, (int)b->width, (int)b->height,
            b->fb_pixels, (int)b->stride);
    } else {
        output->renderbuffer = pixman->create_image(
            base, fmt, target_mode->width, target_mode->height);
    }
    if (!output->renderbuffer) {
        silt_console_log("WESTON_SILT_ERR: resize_renderbuffer");
        return -1;
    }

    output->first_repaint = true;
    weston_output_damage(base);
    return 0;
}

static void
silt_output_destroy(struct weston_output *base)
{
    struct silt_output *output = to_silt_output(base);
    if (output->backend && output->backend->output == output)
        output->backend->output = NULL;
    silt_output_disable(&output->base);
    weston_output_release(&output->base);
    free(output);
}

static struct weston_output *
silt_output_create(struct weston_backend *backend, const char *name)
{
    struct silt_backend *b = container_of(backend, struct silt_backend, base);
    struct silt_output *output = zalloc(sizeof *output);
    struct weston_mode init_mode = {
        .flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        .width = (int32_t)b->width,
        .height = (int32_t)b->height,
        .refresh = 60000,
    };
    if (!output)
        return NULL;

    weston_output_init(&output->base, b->compositor, name);
    output->backend = b;

    weston_output_set_single_mode(&output->base, &init_mode);

    output->base.destroy = silt_output_destroy;
    output->base.enable = silt_output_enable;
    output->base.disable = silt_output_disable;
    output->base.start_repaint_loop = silt_output_start_repaint_loop;
    output->base.repaint = silt_output_repaint;
    output->base.attach_head = NULL;
    output->base.assign_planes = NULL;
    output->base.set_backlight = NULL;
    output->base.set_dpms = NULL;
    output->base.switch_mode = silt_output_switch_mode;

    b->output = output;
    weston_compositor_add_pending_output(&output->base, b->compositor);
    return &output->base;
}

static void
silt_destroy(struct weston_backend *backend)
{
    struct silt_backend *b = container_of(backend, struct silt_backend, base);
    struct weston_head *base, *next;

    if (b->input_thread_started) {
        __atomic_store_n(&b->input_stop, 1U, __ATOMIC_RELEASE);
        if (b->input_stop_event)
            (void)sys_event_signal(b->input_stop_event, 1U);
        pthread_join(b->input_thread, NULL);
        b->input_thread_started = false;
        b->wait_count = 0U;
    }
    if (b->input_fd_source)
        wl_event_source_remove(b->input_fd_source);
    if (b->input_efd >= 0) {
        close(b->input_efd);
        b->input_efd = -1;
    }
    if (b->input_stop_event) {
        (void)sys_handle_close(b->input_stop_event);
        b->input_stop_event = 0;
    }
    pthread_mutex_destroy(&b->wake_lock);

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
    if (b->display_event) {
        (void)sys_handle_close(b->display_event);
        b->display_event = 0;
    }
    if (b->display_handle) {
        (void)sys_handle_close(b->display_handle);
        b->display_handle = 0;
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

    b->input_efd = -1;
    pthread_mutex_init(&b->wake_lock, NULL);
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
                NevaServiceResult dev = sys_service_call(
                    b->display_handle, DISPLAY_DRIVER_RPC_DUP_EVENT,
                    0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
                if (dev.status == NEVA_STATUS_OK && dev.handle)
                    b->display_event = dev.handle;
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

    b->abs_x = (double)b->width * 0.5;
    b->abs_y = (double)b->height * 0.5;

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
        char ibuf[128];
        snprintf(ibuf, sizeof(ibuf),
                 "WESTON_SILT_INPUT[%u]: name=%.31s caps=0x%llx",
                 b->input_count, info.device_name,
                 (unsigned long long)info.capabilities);
        silt_console_log_tag("[\033[1;36m INFO \033[0m]  ::  ", ibuf);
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
    uint32_t valid_events = 0;
    for (uint32_t i = 0; i < b->input_count; i++) {
        if (b->input_events[i])
            valid_events++;
    }
    if (valid_events > 0U || b->display_event) {
        b->input_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        b->input_stop_event = sys_event_create(0, UINT64_MAX);
        if (b->input_efd >= 0 && b->input_stop_event) {
            b->input_fd_source = wl_event_loop_add_fd(
                loop, b->input_efd, WL_EVENT_READABLE,
                silt_input_fd_handler, b);
            if (b->input_fd_source) {
                b->wait_count = 0U;
                b->wait_handles[b->wait_count] = b->input_stop_event;
                b->wait_bits[b->wait_count] = 0U;
                b->wait_count++;

                if (b->display_event && b->wait_count < SILT_MAX_WAIT_HANDLES) {
                    b->wait_handles[b->wait_count] = b->display_event;
                    b->wait_bits[b->wait_count] = SILT_WAKE_DISPLAY_BIT;
                    b->wait_count++;
                }
                uint32_t attached_inputs = 0U;
                for (uint32_t i = 0;
                     i < b->input_count && b->wait_count < SILT_MAX_WAIT_HANDLES;
                     i++) {
                    if (!b->input_events[i])
                        continue;
                    b->wait_handles[b->wait_count] = b->input_events[i];
                    b->wait_bits[b->wait_count] = (1U << i);
                    b->wait_count++;
                    attached_inputs |= (1U << i);
                }

                if (b->wait_count > 1U) {
                    pthread_attr_t attr;
                    bool have_attr = (pthread_attr_init(&attr) == 0);
                    if (have_attr)
                        (void)pthread_attr_setstacksize(&attr, 65536U);
                    if (pthread_create(&b->input_thread,
                                       have_attr ? &attr : NULL,
                                       silt_event_waiter_main, b) == 0) {
                        b->input_thread_started = true;
                        b->input_event_mask = attached_inputs;
                    }
                    if (have_attr)
                        (void)pthread_attr_destroy(&attr);
                }
            }
        }
        if (b->input_thread_started) {
            if (b->input_event_mask != 0U) {
                pthread_mutex_lock(&b->wake_lock);
                b->input_ready_mask |= b->input_event_mask;
                bool need_write = (b->wake_pending == 0U);
                b->wake_pending = 1U;
                pthread_mutex_unlock(&b->wake_lock);
                if (need_write) {
                    uint64_t one = 1;
                    (void)write(b->input_efd, &one, sizeof(one));
                }
            }
        } else {
            if (b->input_fd_source) {
                wl_event_source_remove(b->input_fd_source);
                b->input_fd_source = NULL;
            }
            if (b->input_efd >= 0) {
                close(b->input_efd);
                b->input_efd = -1;
            }
            if (b->input_stop_event) {
                (void)sys_handle_close(b->input_stop_event);
                b->input_stop_event = 0;
            }
        }
    }
    uint32_t all_inputs_mask = (b->input_count >= 32U)
        ? 0xFFFFFFFFU : ((1U << b->input_count) - 1U);
    if ((all_inputs_mask & ~b->input_event_mask) != 0U) {
        b->input_timer =
            wl_event_loop_add_timer(loop, silt_input_timer_handler, b);
        if (!b->input_timer) {
            silt_console_log("WESTON_SILT_ERR: input_timer");
            goto err;
        }
        wl_event_source_timer_update(b->input_timer, 8);
    }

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
