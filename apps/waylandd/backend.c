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
#include <unistd.h>

#define INITD_CONTROL_READY 1U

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

static void* input_wait_thread_main(void* arg) {
    WaylanddCompositor* comp = (WaylanddCompositor*)arg;
    uint32_t handles[6];
    uint32_t n = 0;

    handles[n++] = comp->input_stop_event;
    for (uint32_t i = 0; i < comp->input_count && i < 4U; i++) {
        if (comp->input_events[i]) {
            handles[n++] = comp->input_events[i];
        }
    }

    while (!__atomic_load_n(&comp->input_stop, __ATOMIC_ACQUIRE)) {
        NevaStatus st = sys_event_wait_any(
            handles, n, NEVA_DEADLINE_INFINITE, 0);
        if (__atomic_load_n(&comp->input_stop, __ATOMIC_ACQUIRE)) {
            break;
        }
        if (st == NEVA_STATUS_OK) {
            uint8_t byte = 1U;
            (void)write(comp->input_pipe_w, &byte, sizeof(byte));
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
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
    waylandd_backend_poll_inputs_force(comp, 1);
    return 0;
}

int waylandd_backend_init(WaylanddCompositor* comp) {
    comp->input_pipe_r = -1;
    comp->input_pipe_w = -1;
    comp->input_fd_source = NULL;
    comp->input_stop_event = NEVA_INVALID_HANDLE;
    comp->input_stop = 0;
    comp->input_thread_started = 0;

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

    static const char* const input_names[4] = {
        "input0", "input1", "input2", "input3",
    };
    comp->input_count = 0;
    for (uint32_t i = 0; i < 4U; i++) {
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
    if (valid_events != comp->input_count) {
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

    if (pthread_create(&comp->input_thread, NULL,
                       input_wait_thread_main, comp) != 0) {
        wl_event_source_remove(comp->input_fd_source);
        comp->input_fd_source = NULL;
        (void)sys_handle_close(comp->input_stop_event);
        comp->input_stop_event = NEVA_INVALID_HANDLE;
        close(comp->input_pipe_r);
        close(comp->input_pipe_w);
        comp->input_pipe_r = -1;
        comp->input_pipe_w = -1;
        return -1;
    }

    comp->input_thread_started = 1;
    uint8_t kick = 1U;
    (void)write(comp->input_pipe_w, &kick, sizeof(kick));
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
    NevaStartupHandleV1 rec;
    uint32_t con = 1U;
    if (neva_startup_find("console", &rec) == NEVA_STATUS_OK && rec.handle) {
        con = rec.handle;
    }
    size_t len = strlen(msg);
    if (len > 0) (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)msg, len);
    (void)sys_rpc(con, CONSOLE_RPC_PUTC, '\n', 0);
}

uint32_t waylandd_backend_uptime_ms(WaylanddCompositor* comp) {
    if (!comp || !comp->system_handle) return 0U;
    return (uint32_t)sys_rpc(comp->system_handle, SYSTEM_RPC_UPTIME, 0, 0);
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

void waylandd_backend_poll_inputs_force(WaylanddCompositor* comp,
                                        int skip_event_check) {
    for (uint32_t i = 0; i < comp->input_count; i++) {
        if (!skip_event_check && comp->input_events[i]) {
            if (sys_event_wait(comp->input_events[i], 0, EVENT_WAIT_NONBLOCK)
                != NEVA_STATUS_OK) {
                continue;
            }
        }
        for (;;) {
            NevaInputBatchV1 batch = {0};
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
                waylandd_seat_handle_event(
                    &comp->seat,
                    batch.events[j].type,
                    batch.events[j].code,
                    batch.events[j].value);
            }
            if (!batch.has_more || batch.count == 0) break;
        }
    }
}

void waylandd_backend_poll_inputs(WaylanddCompositor* comp) {
    waylandd_backend_poll_inputs_force(comp, 0);
}

void waylandd_backend_cleanup(WaylanddCompositor* comp) {
    if (comp->input_thread_started) {
        __atomic_store_n(&comp->input_stop, 1U, __ATOMIC_RELEASE);
        if (comp->input_stop_event) {
            (void)sys_event_signal(comp->input_stop_event, 1);
        }
        (void)pthread_join(comp->input_thread, NULL);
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
    if (comp->shadow_pixels) {
        free(comp->shadow_pixels);
        comp->shadow_pixels = NULL;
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
