#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ffi.h>
#include <wayland-client.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "M7B CHECK FAILED (%s:%d): %s (errno=%d)\n",        \
                    __FILE__, __LINE__, #cond, errno);                           \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static uint64_t ffi_target_add4(int a, long b, int c, uint64_t d) {
    return (uint64_t)a + (uint64_t)b + (uint64_t)c + d;
}

static int test_ffi(void) {
    ffi_cif cif;
    ffi_type* args[4] = {
        &ffi_type_sint, &ffi_type_slong, &ffi_type_sint, &ffi_type_uint64,
    };
    CHECK(ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 4, &ffi_type_uint64, args)
          == FFI_OK);

    int a = 17;
    long b = 1000L;
    int c = -5;
    uint64_t d = 0x100000000ULL;
    void* values[4] = { &a, &b, &c, &d };
    uint64_t rval = 0;

    ffi_call(&cif, FFI_FN(ffi_target_add4), &rval, values);
    CHECK(rval == 0x1000003f4ULL);
    printf("M7B_FFI: PASS\n");
    return 0;
}

typedef struct {
    struct wl_resource* attached_buffer;
    int committed;
    int pixel_ok;
} M7bServerState;

static void srv_surface_destroy(struct wl_client* client,
                                struct wl_resource* resource) {
    wl_resource_destroy(resource);
}

static void srv_surface_attach(struct wl_client* client,
                               struct wl_resource* resource,
                               struct wl_resource* buffer,
                               int32_t x, int32_t y) {
    M7bServerState* st = wl_resource_get_user_data(resource);
    st->attached_buffer = buffer;
}

static void srv_surface_damage(struct wl_client* client,
                               struct wl_resource* resource,
                               int32_t x, int32_t y,
                               int32_t width, int32_t height) {
}

static void srv_surface_frame(struct wl_client* client,
                              struct wl_resource* resource,
                              uint32_t callback) {
}

static void srv_surface_set_opaque_region(struct wl_client* client,
                                          struct wl_resource* resource,
                                          struct wl_resource* region) {
}

static void srv_surface_set_input_region(struct wl_client* client,
                                         struct wl_resource* resource,
                                         struct wl_resource* region) {
}

static void srv_surface_commit(struct wl_client* client,
                               struct wl_resource* resource) {
    M7bServerState* st = wl_resource_get_user_data(resource);
    if (!st->attached_buffer) return;
    struct wl_shm_buffer* shm_buf = wl_shm_buffer_get(st->attached_buffer);
    if (!shm_buf) return;

    wl_shm_buffer_begin_access(shm_buf);
    int32_t w = wl_shm_buffer_get_width(shm_buf);
    int32_t h = wl_shm_buffer_get_height(shm_buf);
    int32_t stride = wl_shm_buffer_get_stride(shm_buf);
    const uint32_t* pixels = wl_shm_buffer_get_data(shm_buf);
    if (w == 4 && h == 4 && stride == 16 && pixels
        && pixels[0] == 0xFF112233U && pixels[15] == 0xFF112233U) {
        st->pixel_ok = 1;
    }
    wl_shm_buffer_end_access(shm_buf);
    st->committed = 1;
}

static void srv_surface_set_buffer_transform(struct wl_client* client,
                                             struct wl_resource* resource,
                                             int32_t transform) {
}

static void srv_surface_set_buffer_scale(struct wl_client* client,
                                         struct wl_resource* resource,
                                         int32_t scale) {
}

static void srv_surface_damage_buffer(struct wl_client* client,
                                      struct wl_resource* resource,
                                      int32_t x, int32_t y,
                                      int32_t width, int32_t height) {
}

static const struct wl_surface_interface g_srv_surface_impl = {
    .destroy = srv_surface_destroy,
    .attach = srv_surface_attach,
    .damage = srv_surface_damage,
    .frame = srv_surface_frame,
    .set_opaque_region = srv_surface_set_opaque_region,
    .set_input_region = srv_surface_set_input_region,
    .commit = srv_surface_commit,
    .set_buffer_transform = srv_surface_set_buffer_transform,
    .set_buffer_scale = srv_surface_set_buffer_scale,
    .damage_buffer = srv_surface_damage_buffer,
};

static void srv_comp_create_surface(struct wl_client* client,
                                    struct wl_resource* resource,
                                    uint32_t id) {
    M7bServerState* st = wl_resource_get_user_data(resource);
    struct wl_resource* surf = wl_resource_create(
        client, &wl_surface_interface, wl_resource_get_version(resource), id);
    if (surf) wl_resource_set_implementation(surf, &g_srv_surface_impl, st, NULL);
}

static void srv_comp_create_region(struct wl_client* client,
                                   struct wl_resource* resource,
                                   uint32_t id) {
}

static const struct wl_compositor_interface g_srv_comp_impl = {
    .create_surface = srv_comp_create_surface,
    .create_region = srv_comp_create_region,
};

static void srv_comp_bind(struct wl_client* client, void* data,
                          uint32_t version, uint32_t id) {
    struct wl_resource* res = wl_resource_create(
        client, &wl_compositor_interface, version < 4U ? version : 4U, id);
    if (res) wl_resource_set_implementation(res, &g_srv_comp_impl, data, NULL);
}

typedef struct {
    struct wl_compositor* compositor;
    struct wl_shm* shm;
} M7bClientState;

static void cli_registry_global(void* data, struct wl_registry* reg,
                                uint32_t name, const char* interface,
                                uint32_t version) {
    M7bClientState* st = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        st->compositor = wl_registry_bind(
            reg, name, &wl_compositor_interface, version < 4U ? version : 4U);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        st->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    }
}

static void cli_registry_global_remove(void* data, struct wl_registry* reg,
                                       uint32_t name) {
}

static const struct wl_registry_listener g_cli_reg_listener = {
    .global = cli_registry_global,
    .global_remove = cli_registry_global_remove,
};

static int run_wayland_client(void) {
    struct wl_display* dpy = wl_display_connect("wayland-m7b");
    if (!dpy) return 10;

    M7bClientState st = { 0 };
    struct wl_registry* reg = wl_display_get_registry(dpy);
    if (!reg) return 11;
    wl_registry_add_listener(reg, &g_cli_reg_listener, &st);
    if (wl_display_roundtrip(dpy) < 0) return 12;
    if (!st.compositor || !st.shm) return 13;

    int fd = memfd_create("wl-m7b-shm", MFD_CLOEXEC);
    if (fd < 0) return 14;
    if (ftruncate(fd, 64) != 0) return 15;
    uint32_t* px = mmap(NULL, 64, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) return 16;
    for (int i = 0; i < 16; i++) px[i] = 0xFF112233U;

    struct wl_shm_pool* pool = wl_shm_create_pool(st.shm, fd, 64);
    if (!pool) return 17;
    struct wl_buffer* buf = wl_shm_pool_create_buffer(
        pool, 0, 4, 4, 16, WL_SHM_FORMAT_ARGB8888);
    if (!buf) return 18;
    struct wl_surface* surf = wl_compositor_create_surface(st.compositor);
    if (!surf) return 19;

    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 4, 4);
    wl_surface_commit(surf);
    if (wl_display_roundtrip(dpy) < 0) return 20;

    wl_surface_destroy(surf);
    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    (void)munmap(px, 64);
    (void)close(fd);
    wl_shm_destroy(st.shm);
    wl_compositor_destroy(st.compositor);
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    return 0;
}

static int test_wayland_shm(void) {
    CHECK(setenv("XDG_RUNTIME_DIR", "/tmp", 1) == 0);
    (void)unlink("/tmp/wayland-m7b");
    (void)unlink("/tmp/wayland-m7b.lock");

    struct wl_display* dpy = wl_display_create();
    CHECK(dpy != NULL);
    CHECK(wl_display_add_socket(dpy, "wayland-m7b") == 0);
    CHECK(wl_display_init_shm(dpy) == 0);

    M7bServerState srv_state = { 0 };
    CHECK(wl_global_create(dpy, &wl_compositor_interface, 4,
                           &srv_state, srv_comp_bind) != NULL);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        _exit(run_wayland_client());
    }

    struct wl_event_loop* loop = wl_display_get_event_loop(dpy);
    for (int iter = 0; iter < 50 && !srv_state.committed; iter++) {
        wl_display_flush_clients(dpy);
        wl_event_loop_dispatch(loop, 100);
    }
    wl_display_flush_clients(dpy);

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(srv_state.committed == 1);
    CHECK(srv_state.pixel_ok == 1);

    wl_display_destroy(dpy);
    (void)unlink("/tmp/wayland-m7b");
    (void)unlink("/tmp/wayland-m7b.lock");
    printf("M7B_WAYLAND_SHM: PASS\n");
    return 0;
}

static int test_xkbcommon(void) {
    static const char* const keymap_str =
        "xkb_keymap {\n"
        "  xkb_keycodes \"m7b\" {\n"
        "    minimum = 8;\n"
        "    maximum = 255;\n"
        "    <AC01> = 38;\n"
        "    <LFSH> = 50;\n"
        "  };\n"
        "  xkb_types \"m7b\" {\n"
        "    virtual_modifiers Dummy;\n"
        "    type \"ALPHABETIC\" {\n"
        "      modifiers = Shift;\n"
        "      map[Shift] = Level2;\n"
        "      level_name[Level1] = \"Base\";\n"
        "      level_name[Level2] = \"Caps\";\n"
        "    };\n"
        "    type \"ONE_LEVEL\" {\n"
        "      modifiers = none;\n"
        "      level_name[Level1] = \"Any\";\n"
        "    };\n"
        "  };\n"
        "  xkb_compatibility \"m7b\" {\n"
        "    interpret Any+AnyOf(all) { action = SetMods(modifiers=modMapMods); };\n"
        "  };\n"
        "  xkb_symbols \"m7b\" {\n"
        "    key <AC01> { type=\"ALPHABETIC\", [ a, A ] };\n"
        "    key <LFSH> { type=\"ONE_LEVEL\", [ Shift_L ] };\n"
        "    modifier_map Shift { <LFSH> };\n"
        "  };\n"
        "};\n";

    struct xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
    CHECK(ctx != NULL);

    struct xkb_keymap* keymap = xkb_keymap_new_from_string(
        ctx, keymap_str, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    CHECK(keymap != NULL);

    struct xkb_state* state = xkb_state_new(keymap);
    CHECK(state != NULL);

    char utf8[8];
    CHECK(xkb_state_key_get_one_sym(state, 38) == XKB_KEY_a);
    CHECK(xkb_state_key_get_utf8(state, 38, utf8, sizeof(utf8)) == 1);
    CHECK(strcmp(utf8, "a") == 0);

    (void)xkb_state_update_key(state, 50, XKB_KEY_DOWN);
    CHECK(xkb_state_key_get_one_sym(state, 38) == XKB_KEY_A);
    CHECK(xkb_state_key_get_utf8(state, 38, utf8, sizeof(utf8)) == 1);
    CHECK(strcmp(utf8, "A") == 0);

    xkb_state_unref(state);
    xkb_keymap_unref(keymap);
    xkb_context_unref(ctx);
    printf("M7B_XKB: PASS\n");
    return 0;
}

int main(void) {
    if (test_ffi() != 0) return 1;
    if (test_wayland_shm() != 0) return 1;
    if (test_xkbcommon() != 0) return 1;
    printf("M7B_ALL: PASS\n");
    return 0;
}
