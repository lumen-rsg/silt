#include "waylandd.h"

#include "display_service.h"
#include "input_service.h"
#include "libneva.h"
#include "service.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define INITD_CONTROL_READY 1U
#define WAYLANDD_SYS_EVENT_WAIT_ANY_EX 82ULL

static pthread_mutex_t g_input_wake_lock = PTHREAD_MUTEX_INITIALIZER;

static inline NevaStatus waylandd_event_wait_any_ex(
    const uint32_t* handles, uint32_t count, uint64_t deadline_ns,
    uint32_t flags, uint64_t signal_epoch,
    uint32_t* ready_index_out, uint64_t* ready_mask_out) {
#ifdef SYS_EVENT_WAIT_ANY_EX
    return sys_event_wait_any_ex(handles, count, deadline_ns, flags,
                                 signal_epoch, ready_index_out, ready_mask_out);
#else
    NevaArchSyscallRet5 ret;
    neva_arch_syscall_ret5(WAYLANDD_SYS_EVENT_WAIT_ANY_EX,
                           (uint64_t)(uintptr_t)handles, (uint64_t)count,
                           deadline_ns, (uint64_t)flags, signal_epoch, &ret);
    if (ready_index_out) *ready_index_out = (uint32_t)ret.r1;
    if (ready_mask_out) *ready_mask_out = ret.r2;
    return (NevaStatus)(int64_t)ret.r0;
#endif
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int set_fd_nonblock_cloexec(int fd) {
    int fd_fl = fcntl(fd, F_GETFD, 0);
    if (fd_fl < 0 || fcntl(fd, F_SETFD, fd_fl | FD_CLOEXEC) < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return -1;
    return 0;
}

/* Single input event multiplexer using SYS_EVENT_WAIT_ANY_EX (NV-H17 / SILT-H45):
 * wakes with the exact ready index/bitmask so only the woken input driver is read. */
static void* input_waiter_main(void* arg) {
    WaylanddCompositor* comp = (WaylanddCompositor*)arg;
    const uint32_t* handles = comp->input_wait_handles;
    const uint32_t* bits_map = comp->input_wait_bits;
    uint32_t count = comp->input_wait_count;
    int use_ex = 1;

    while (!__atomic_load_n(&comp->input_stop, __ATOMIC_ACQUIRE)) {
        uint32_t ready_idx = UINT32_MAX;
        uint64_t ready_mask = 0ULL;
        NevaStatus st;

        if (use_ex) {
            st = waylandd_event_wait_any_ex(handles, count,
                                            NEVA_DEADLINE_INFINITE, 0U, 0ULL,
                                            &ready_idx, &ready_mask);
            if (st == NEVA_STATUS_NOT_SUPPORTED) {
                use_ex = 0;
                continue;
            }
        } else {
            st = sys_event_wait_any(handles, count, NEVA_DEADLINE_INFINITE, 0U);
            if (st == NEVA_STATUS_OK) {
                ready_mask = ((1ULL << count) - 1ULL) & ~1ULL;
            }
        }

        if (__atomic_load_n(&comp->input_stop, __ATOMIC_ACQUIRE)) {
            break;
        }
        if (st == NEVA_STATUS_OK) {
            if (ready_mask == 0ULL && ready_idx < count) {
                ready_mask = (1ULL << ready_idx);
            }
            if (ready_mask & 1ULL) {
                break;
            }
            uint32_t bits = 0U;
            for (uint32_t k = 1U; k < count; k++) {
                if ((ready_mask & (1ULL << k)) == 0ULL) continue;
                bits |= bits_map[k];
                if (use_ex && k != ready_idx) {
                    (void)sys_event_wait(handles[k], 0ULL, EVENT_WAIT_NONBLOCK);
                }
            }
            if (bits == 0U) {
                for (uint32_t k = 1U; k < count; k++) bits |= bits_map[k];
            }
            if (bits != 0U) {
                pthread_mutex_lock(&g_input_wake_lock);
                comp->input_ready_mask |= bits;
                int need_write = (comp->input_wake_pending == 0U);
                comp->input_wake_pending = 1U;
                pthread_mutex_unlock(&g_input_wake_lock);
                if (need_write) {
                    uint8_t byte = 1U;
                    (void)write(comp->input_pipe_w, &byte, sizeof(byte));
                }
            }
        } else if (st != NEVA_STATUS_INTERRUPTED
                   && st != NEVA_STATUS_WOULD_BLOCK) {
            break;
        }
    }
    return NULL;
}

static int on_input_pipe_readable(int fd, uint32_t mask, void* data) {
    (void)mask;
    WaylanddCompositor* comp = (WaylanddCompositor*)data;
    uint8_t buf[64];
    (void)read(fd, buf, sizeof(buf));
    pthread_mutex_lock(&g_input_wake_lock);
    comp->input_wake_pending = 0U;
    uint32_t ready = comp->input_ready_mask;
    comp->input_ready_mask = 0U;
    pthread_mutex_unlock(&g_input_wake_lock);
    if (ready != 0U) {
        waylandd_backend_poll_inputs_mask(comp, ready, 1);
    }
    return 0;
}

int waylandd_backend_init(WaylanddCompositor* comp) {
    comp->input_pipe_r = -1;
    comp->input_pipe_w = -1;
    comp->input_fd_source = NULL;
    comp->input_stop_event = NEVA_INVALID_HANDLE;
    comp->input_stop = 0;
    comp->input_thread_started = 0;
    comp->input_wait_count = 0;
    comp->input_event_mask = 0;
    comp->input_ready_mask = 0;
    comp->input_wake_pending = 0;
    comp->cursor_pixels = NULL;
    comp->cursor_bytes = 0;
    comp->hw_cursor_supported = 0;
    comp->hw_cursor_active = 0;

    comp->system_handle = startup_handle("system", 0);
    comp->display_handle = startup_handle("display", 0);

    if (comp->display_handle) {
        NevaDisplayInfoV1 info = {0};
        NevaServiceResult res = sys_service_call(
            comp->display_handle, DISPLAY_DRIVER_RPC_OPEN_FB,
            (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
            NEVA_DEADLINE_INFINITE);
        if (res.status == NEVA_STATUS_OK && res.handle
            && info.magic == NEVA_DISPLAY_INFO_MAGIC
            && info.width > 0 && info.height > 0 && info.fb_bytes > 0) {
            void* mapped = sys_mmap(
                0, info.fb_bytes, VM_PROT_READ | VM_PROT_WRITE,
                VM_MAP_SHARED | VM_MAP_DONTFORK, res.handle, 0);
            (void)sys_handle_close(res.handle);
            if (mapped && mapped != (void*)(intptr_t)-1) {
                comp->width = info.width;
                comp->height = info.height;
                comp->stride = info.stride;
                comp->fb_bytes = info.fb_bytes;
                comp->fb_pixels = (uint32_t*)mapped;
                comp->fb_is_vmo = 1;
                comp->display_generation = info.generation;
                comp->is_virtio_gpu = 1;
                if ((info.flags & NEVA_DISPLAY_INFO_FLAG_CURSOR) != 0U) {
                    NevaServiceResult cres = sys_service_call(
                        comp->display_handle, DISPLAY_DRIVER_RPC_OPEN_CURSOR,
                        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
                    if (cres.status == NEVA_STATUS_OK && cres.handle) {
                        uint64_t cbytes = (uint64_t)NEVA_DISPLAY_CURSOR_WIDTH
                            * (uint64_t)NEVA_DISPLAY_CURSOR_HEIGHT * 4ULL;
                        void* cmapped = sys_mmap(
                            0, cbytes, VM_PROT_READ | VM_PROT_WRITE,
                            VM_MAP_SHARED | VM_MAP_DONTFORK, cres.handle, 0);
                        (void)sys_handle_close(cres.handle);
                        if (cmapped && cmapped != (void*)(intptr_t)-1) {
                            comp->cursor_pixels = (uint32_t*)cmapped;
                            comp->cursor_bytes = cbytes;
                            comp->hw_cursor_supported = 1;
                        }
                    } else if (cres.handle) {
                        (void)sys_handle_close(cres.handle);
                    }
                }
            }
        } else if (res.handle) {
            (void)sys_handle_close(res.handle);
        }
    }

    if (!comp->is_virtio_gpu) {
        comp->width = 800U;
        comp->height = 600U;
        comp->stride = comp->width * 4U;
        comp->fb_bytes = (uint64_t)comp->stride * comp->height;
        comp->fb_pixels = NULL;
        comp->fb_is_vmo = 0;
    }

    static const char* const input_names[WAYLANDD_MAX_INPUTS] = {
        "input0", "input1", "input2", "input3",
    };
    comp->input_count = 0;
    for (uint32_t i = 0; i < WAYLANDD_MAX_INPUTS; i++) {
        uint32_t h = startup_handle(input_names[i], 0);
        if (!h) continue;
        NevaInputInfoV1 info = {0};
        if (sys_service_call(
                h, INPUT_DRIVER_RPC_QUERY, (uint64_t)(uintptr_t)&info,
                0, 0, sizeof(info), NEVA_DEADLINE_INFINITE).status
                != NEVA_STATUS_OK) {
            continue;
        }
        NevaServiceResult ev = sys_service_call(
            h, INPUT_DRIVER_RPC_DUP_EVENT, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        comp->input_handles[comp->input_count] = h;
        comp->input_events[comp->input_count] =
            (ev.status == NEVA_STATUS_OK) ? ev.handle : NEVA_INVALID_HANDLE;
        comp->input_count++;
    }
    return 0;
}

int waylandd_backend_start_input_wakeup(WaylanddCompositor* comp) {
    if (!comp || !comp->loop || comp->input_count == 0) return 0;

    uint32_t valid_events = 0;
    for (uint32_t i = 0; i < comp->input_count; i++) {
        if (comp->input_events[i]) valid_events++;
    }
    if (valid_events == 0U) {
        return 0;
    }

    int pfd[2] = { -1, -1 };
    if (pipe(pfd) != 0) return -1;
    if (set_fd_nonblock_cloexec(pfd[0]) != 0
        || set_fd_nonblock_cloexec(pfd[1]) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    int64_t stop_ev = sys_event_create(0, UINT64_MAX);
    if (stop_ev <= 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    comp->input_pipe_r = pfd[0];
    comp->input_pipe_w = pfd[1];
    comp->input_stop_event = (uint32_t)stop_ev;
    __atomic_store_n(&comp->input_stop, 0U, __ATOMIC_RELEASE);

    comp->input_fd_source = wl_event_loop_add_fd(
        comp->loop, comp->input_pipe_r, WL_EVENT_READABLE,
        on_input_pipe_readable, comp);
    if (!comp->input_fd_source) {
        (void)sys_handle_close(comp->input_stop_event);
        comp->input_stop_event = NEVA_INVALID_HANDLE;
        close(comp->input_pipe_r);
        close(comp->input_pipe_w);
        comp->input_pipe_r = -1;
        comp->input_pipe_w = -1;
        return -1;
    }

    comp->input_wait_count = 0U;
    comp->input_wait_handles[comp->input_wait_count] = comp->input_stop_event;
    comp->input_wait_bits[comp->input_wait_count] = 0U;
    comp->input_wait_count++;

    uint32_t attached_mask = 0U;
    for (uint32_t i = 0;
         i < comp->input_count && comp->input_wait_count < WAYLANDD_MAX_WAIT_HANDLES;
         i++) {
        if (!comp->input_events[i]) continue;
        comp->input_wait_handles[comp->input_wait_count] = comp->input_events[i];
        comp->input_wait_bits[comp->input_wait_count] = (1U << i);
        comp->input_wait_count++;
        attached_mask |= (1U << i);
    }

    pthread_attr_t attr;
    int have_attr = (pthread_attr_init(&attr) == 0);
    if (have_attr) {
        (void)pthread_attr_setstacksize(&attr, 65536U);
    }
    int created = (comp->input_wait_count > 1U
        && pthread_create(&comp->input_thread, have_attr ? &attr : NULL,
                          input_waiter_main, comp) == 0);
    if (have_attr) {
        (void)pthread_attr_destroy(&attr);
    }

    if (!created) {
        wl_event_source_remove(comp->input_fd_source);
        comp->input_fd_source = NULL;
        (void)sys_handle_close(comp->input_stop_event);
        comp->input_stop_event = NEVA_INVALID_HANDLE;
        close(comp->input_pipe_r);
        close(comp->input_pipe_w);
        comp->input_pipe_r = -1;
        comp->input_pipe_w = -1;
        comp->input_wait_count = 0U;
        return -1;
    }

    comp->input_event_mask = attached_mask;
    comp->input_thread_started = 1;
    pthread_mutex_lock(&g_input_wake_lock);
    comp->input_ready_mask |= comp->input_event_mask;
    int need_kick = (comp->input_wake_pending == 0U);
    comp->input_wake_pending = 1U;
    pthread_mutex_unlock(&g_input_wake_lock);
    if (need_kick) {
        uint8_t kick = 1U;
        (void)write(comp->input_pipe_w, &kick, sizeof(kick));
    }
    return 0;
}

void waylandd_backend_notify_ready(void) {
    uint32_t control = startup_handle(
        "control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!control) return;
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    (void)sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
}

void waylandd_log(const char* msg) {
    if (!msg) return;
    static uint32_t cached_con = 0U;
    uint32_t con = __atomic_load_n(&cached_con, __ATOMIC_ACQUIRE);
    if (!con) {
        NevaStartupHandleV1 rec;
        con = 1U;
        if (neva_startup_find("console", &rec) == NEVA_STATUS_OK && rec.handle) {
            con = rec.handle;
        }
        __atomic_store_n(&cached_con, con, __ATOMIC_RELEASE);
    }
    char line[384];
    size_t len = strlen(msg);
    if (len < sizeof(line) - 1U) {
        memcpy(line, msg, len);
        line[len] = '\n';
        (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)line, len + 1U);
    } else {
        (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)msg, len);
        (void)sys_rpc(con, CONSOLE_RPC_PUTC, '\n', 0);
    }
}

uint64_t waylandd_backend_monotonic_ns(void) {
    struct timespec ts = { 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }
    return 0ULL;
}

uint32_t waylandd_backend_uptime_ms(WaylanddCompositor* comp) {
    (void)comp;
    return (uint32_t)(waylandd_backend_monotonic_ns() / 1000000ULL);
}

void waylandd_backend_flush(WaylanddCompositor* comp, uint32_t x, uint32_t y,
                            uint32_t w, uint32_t h) {
    if (!comp->is_virtio_gpu || !comp->display_handle || w == 0 || h == 0) {
        return;
    }
    NevaDisplayFlushV1 req = {
        .magic = NEVA_DISPLAY_FLUSH_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(req),
        .x = x,
        .y = y,
        .width = w,
        .height = h,
        .generation = comp->display_generation,
    };
    (void)sys_service_call(
        comp->display_handle, DISPLAY_DRIVER_RPC_FLUSH,
        (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
}

int waylandd_backend_update_cursor(WaylanddCompositor* comp, int enable,
                                   int update_image, int32_t x, int32_t y,
                                   uint32_t hot_x, uint32_t hot_y) {
    if (!comp || !comp->is_virtio_gpu || !comp->display_handle
        || !comp->hw_cursor_supported) {
        return -1;
    }
    uint32_t flags = 0U;
    if (enable) {
        flags |= NEVA_DISPLAY_CURSOR_FLAG_ENABLE;
        if (update_image) {
            flags |= NEVA_DISPLAY_CURSOR_FLAG_UPDATE_IMAGE;
        } else {
            flags |= NEVA_DISPLAY_CURSOR_FLAG_MOVE_ONLY;
        }
    }
    NevaDisplayCursorV1 req = {
        .magic = NEVA_DISPLAY_CURSOR_MAGIC,
        .version = NEVA_DISPLAY_SERVICE_ABI_VERSION,
        .size = sizeof(req),
        .x = x,
        .y = y,
        .hot_x = hot_x,
        .hot_y = hot_y,
        .flags = flags,
        .generation = comp->display_generation,
    };
    NevaServiceResult res = sys_service_call(
        comp->display_handle, DISPLAY_DRIVER_RPC_CURSOR_UPDATE,
        (uint64_t)(uintptr_t)&req, 0, 0, sizeof(req), NEVA_DEADLINE_INFINITE);
    return (res.status == NEVA_STATUS_OK) ? 0 : -1;
}

void waylandd_backend_poll_inputs_mask(WaylanddCompositor* comp, uint32_t mask,
                                       int skip_event_check) {
    if (!comp || mask == 0U || comp->input_count == 0U) return;
    uint32_t fallback_ms = 0U;
    int have_fallback_ms = 0;

    for (uint32_t i = 0; i < comp->input_count; i++) {
        if ((mask & (1U << i)) == 0U) continue;
        if (!skip_event_check && comp->input_events[i]) {
            if (sys_event_wait(comp->input_events[i], 0, EVENT_WAIT_NONBLOCK)
                != NEVA_STATUS_OK) {
                continue;
            }
        }
        int32_t rel_dx = 0;
        int32_t rel_dy = 0;
        uint32_t rel_ts = 0U;

        for (;;) {
            NevaInputBatchV1 batch;
            batch.magic = 0U;
            batch.count = 0U;
            batch.has_more = 0U;
            NevaServiceResult res = sys_service_call(
                comp->input_handles[i], INPUT_DRIVER_RPC_READ_EVENTS,
                (uint64_t)(uintptr_t)&batch, 0, 0, sizeof(batch),
                NEVA_DEADLINE_INFINITE);
            if (res.status != NEVA_STATUS_OK
                || batch.magic != NEVA_INPUT_BATCH_MAGIC) {
                break;
            }
            if (batch.count > NEVA_INPUT_BATCH_MAX) {
                break;
            }
            for (uint32_t j = 0; j < batch.count; j++) {
                uint16_t type = batch.events[j].type;
                uint16_t code = batch.events[j].code;
                int32_t value = batch.events[j].value;
                uint32_t ts = (uint32_t)batch.events[j].timestamp_ms;
                if (ts == 0U) {
                    if (!have_fallback_ms) {
                        fallback_ms = waylandd_backend_uptime_ms(comp);
                        have_fallback_ms = 1;
                    }
                    ts = fallback_ms;
                }
                if (type == WAYLANDD_EV_REL
                    && (code == WAYLANDD_REL_X || code == WAYLANDD_REL_Y)) {
                    if (code == WAYLANDD_REL_X) rel_dx += value;
                    else rel_dy += value;
                    rel_ts = ts;
                } else if (type == WAYLANDD_EV_SYN) {
                    if (rel_dx != 0 || rel_dy != 0) {
                        waylandd_seat_handle_rel_motion(
                            &comp->seat, rel_dx, rel_dy, rel_ts);
                        rel_dx = 0;
                        rel_dy = 0;
                    }
                } else {
                    if (rel_dx != 0 || rel_dy != 0) {
                        waylandd_seat_handle_rel_motion(
                            &comp->seat, rel_dx, rel_dy, rel_ts);
                        rel_dx = 0;
                        rel_dy = 0;
                    }
                    waylandd_seat_handle_event(
                        &comp->seat, type, code, value, ts);
                }
            }
            if (!batch.has_more || batch.count == 0) break;
        }
        if (rel_dx != 0 || rel_dy != 0) {
            waylandd_seat_handle_rel_motion(
                &comp->seat, rel_dx, rel_dy, rel_ts);
        }
    }
}

void waylandd_backend_poll_inputs(WaylanddCompositor* comp) {
    uint32_t all_mask = (comp->input_count >= 32U)
        ? 0xFFFFFFFFU : ((1U << comp->input_count) - 1U);
    waylandd_backend_poll_inputs_mask(comp, all_mask, 0);
}

void waylandd_backend_cleanup(WaylanddCompositor* comp) {
    if (comp->input_thread_started) {
        __atomic_store_n(&comp->input_stop, 1U, __ATOMIC_RELEASE);
        if (comp->input_stop_event) {
            (void)sys_event_signal(comp->input_stop_event, 1U);
        }
        (void)pthread_join(comp->input_thread, NULL);
        comp->input_wait_count = 0U;
        comp->input_thread_started = 0;
    }
    if (comp->input_fd_source) {
        wl_event_source_remove(comp->input_fd_source);
        comp->input_fd_source = NULL;
    }
    if (comp->input_pipe_r >= 0) {
        close(comp->input_pipe_r);
        comp->input_pipe_r = -1;
    }
    if (comp->input_pipe_w >= 0) {
        close(comp->input_pipe_w);
        comp->input_pipe_w = -1;
    }
    if (comp->input_stop_event) {
        (void)sys_handle_close(comp->input_stop_event);
        comp->input_stop_event = NEVA_INVALID_HANDLE;
    }
    for (uint32_t i = 0; i < comp->input_count; i++) {
        if (comp->input_events[i]) {
            (void)sys_handle_close(comp->input_events[i]);
            comp->input_events[i] = NEVA_INVALID_HANDLE;
        }
    }
    if (comp->cursor_pixels) {
        if (comp->hw_cursor_active) {
            (void)waylandd_backend_update_cursor(comp, 0, 0, 0, 0, 0, 0);
            comp->hw_cursor_active = 0;
        }
        (void)sys_munmap(comp->cursor_pixels, comp->cursor_bytes);
        comp->cursor_pixels = NULL;
        comp->cursor_bytes = 0;
    }
    if (comp->fb_pixels) {
        if (comp->fb_is_vmo) {
            (void)sys_munmap(comp->fb_pixels, comp->fb_bytes);
        } else {
            free(comp->fb_pixels);
        }
        comp->fb_pixels = NULL;
    }
}
