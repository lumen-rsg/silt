#!/usr/bin/env python3
"""Verify M16: Mutter 51.2 headless Wayland compositor + GNOME core pre-deps
(wayland-cursor, at-spi2-core, libei, iso-codes, libudev-zero, libevdev, mtdev,
libgudev, colord, libinput, gnome-desktop) live in SMP4 QEMU."""

from __future__ import annotations

import argparse
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession
from test_m10c_pkg import build_spkg
from test_m11ab_ports import build_disk_image, start_http_server


DLOPEN_PROBE_C = r"""
#include <dlfcn.h>
#include <stdio.h>

typedef struct {
    const char* lib;
    const char* sym;
} LibCheck;

int main(void) {
    static const LibCheck checks[] = {
        {"libwayland-cursor.so.0", "wl_cursor_theme_load"},
        {"libatk-1.0.so.0", "atk_object_get_type"},
        {"libatk-bridge-2.0.so.0", "atk_bridge_adaptor_init"},
        {"libei.so.1", "ei_new_sender"},
        {"libeis.so.1", "eis_new"},
        {"libudev.so.1", "udev_new"},
        {"libgudev-1.0.so.0", "g_udev_client_new"},
        {"libcolord.so.2", "cd_client_new"},
        {"libevdev.so.2", "libevdev_new"},
        {"libmtdev.so.1", "mtdev_new"},
        {"libinput.so.10", "libinput_path_create_context"},
        {"libgnome-desktop-4.so.2", "gnome_get_language_from_locale"},
        {"libmutter-51.so.0", "meta_create_context"},
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        void* h = dlopen(checks[i].lib, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            fprintf(stderr, "dlopen(%s) failed: %s\n", checks[i].lib, dlerror());
            return 1;
        }
        void* s = dlsym(h, checks[i].sym);
        if (!s) {
            fprintf(stderr, "dlsym(%s, %s) failed: %s\n", checks[i].lib, checks[i].sym, dlerror());
            return 2;
        }
    }
    printf("M16_LIBS_DLOPEN: OK\n");
    return 0;
}
"""


WL_CLIENT_C = r"""
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

static struct wl_compositor* g_comp = NULL;
static struct wl_shm* g_shm = NULL;
static struct xdg_wm_base* g_wm = NULL;
static int g_configured = 0;
static int g_frame_done = 0;

static void xdg_wm_ping(void* data, struct xdg_wm_base* wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = { .ping = xdg_wm_ping };

static void reg_global(void* data, struct wl_registry* reg, uint32_t id, const char* iface, uint32_t ver) {
    (void)data;
    (void)ver;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        g_comp = wl_registry_bind(reg, id, &wl_compositor_interface, 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        g_shm = wl_registry_bind(reg, id, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        g_wm = wl_registry_bind(reg, id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(g_wm, &wm_listener, NULL);
    }
}
static void reg_remove(void* data, struct wl_registry* reg, uint32_t id) {
    (void)data; (void)reg; (void)id;
}
static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

static void xdg_surf_conf(void* data, struct xdg_surface* xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
    g_configured = 1;
}
static const struct xdg_surface_listener xdg_surf_listener = { .configure = xdg_surf_conf };

static void xdg_top_conf(void* data, struct xdg_toplevel* xt, int32_t w, int32_t h, struct wl_array* st) {
    (void)data; (void)xt; (void)w; (void)h; (void)st;
}
static void xdg_top_close(void* data, struct xdg_toplevel* xt) {
    (void)data; (void)xt;
}
static const struct xdg_toplevel_listener xdg_top_listener = {
    .configure = xdg_top_conf,
    .close = xdg_top_close,
};

static void frame_done(void* data, struct wl_callback* cb, uint32_t time_ms) {
    (void)data; (void)time_ms;
    wl_callback_destroy(cb);
    g_frame_done = 1;
}
static const struct wl_callback_listener frame_listener = { .done = frame_done };

int main(void) {
    struct wl_display* dpy = wl_display_connect(NULL);
    if (!dpy) {
        fprintf(stderr, "wl_display_connect failed\n");
        return 1;
    }
    struct wl_registry* reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!g_comp || !g_shm || !g_wm) {
        fprintf(stderr, "missing globals: comp=%p shm=%p wm=%p\n", (void*)g_comp, (void*)g_shm, (void*)g_wm);
        return 2;
    }

    struct wl_surface* surf = wl_compositor_create_surface(g_comp);
    struct xdg_surface* xsurf = xdg_wm_base_get_xdg_surface(g_wm, surf);
    xdg_surface_add_listener(xsurf, &xdg_surf_listener, NULL);
    struct xdg_toplevel* xtop = xdg_surface_get_toplevel(xsurf);
    xdg_toplevel_add_listener(xtop, &xdg_top_listener, NULL);
    xdg_toplevel_set_title(xtop, "m16-wl-client");
    wl_surface_commit(surf);
    while (!g_configured) {
        if (wl_display_dispatch(dpy) < 0) return 3;
    }

    const int w = 128, h = 128, stride = w * 4;
    const size_t sz = (size_t)stride * (size_t)h;
    int fd = memfd_create("m16-shm", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)sz) != 0) {
        perror("memfd_create/ftruncate");
        return 4;
    }
    void* px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        perror("mmap");
        return 5;
    }
    memset(px, 0x7f, sz);
    munmap(px, sz);

    struct wl_shm_pool* pool = wl_shm_create_pool(g_shm, fd, (int32_t)sz);
    struct wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    struct wl_callback* cb = wl_surface_frame(surf);
    wl_callback_add_listener(cb, &frame_listener, NULL);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, w, h);
    wl_surface_commit(surf);

    for (int i = 0; i < 64 && !g_frame_done; i++) {
        if (wl_display_dispatch(dpy) < 0) return 6;
    }
    if (!g_frame_done) {
        fprintf(stderr, "did not receive wl_surface.frame callback from Mutter\n");
        return 7;
    }

    wl_buffer_destroy(buf);
    xdg_toplevel_destroy(xtop);
    xdg_surface_destroy(xsurf);
    wl_surface_destroy(surf);
    xdg_wm_base_destroy(g_wm);
    wl_shm_destroy(g_shm);
    wl_compositor_destroy(g_comp);
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    printf("M16_MUTTER_WAYLAND_CLIENT: OK\n");
    return 0;
}
"""


GTK4_CLIENT_C = r"""
#include <gtk/gtk.h>
#include <stdio.h>

static int g_ticks = 0;

static gboolean on_tick(GtkWidget* widget, GdkFrameClock* clock, gpointer user_data) {
    (void)clock;
    GMainLoop* loop = (GMainLoop*)user_data;
    if (++g_ticks >= 2) {
        g_main_loop_quit(loop);
        return G_SOURCE_REMOVE;
    }
    gtk_widget_queue_draw(widget);
    return G_SOURCE_CONTINUE;
}

static void on_activate(GtkApplication* app, gpointer user_data) {
    GMainLoop* loop = (GMainLoop*)user_data;
    GtkWidget* win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win), "Mutter 51.2 GTK4 Test");
    gtk_window_set_default_size(GTK_WINDOW(win), 240, 140);
    GtkWidget* lbl = gtk_label_new("Mutter 51.2 + GTK4 on Silt OS");
    gtk_window_set_child(GTK_WINDOW(win), lbl);
    gtk_widget_add_tick_callback(win, on_tick, loop, NULL);
    gtk_window_present(GTK_WINDOW(win));
}

int main(int argc, char** argv) {
    gtk_init();
    GMainLoop* loop = g_main_loop_new(NULL, FALSE);
    GtkApplication* app = gtk_application_new("org.silt.M16GtkTest", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), loop);
    g_application_register(G_APPLICATION(app), NULL, NULL);
    g_application_activate(G_APPLICATION(app));
    g_timeout_add_seconds(60, (GSourceFunc)g_main_loop_quit, loop);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    g_object_unref(app);
    if (g_ticks < 1) {
        fprintf(stderr, "GTK4 window received %d frame ticks from Mutter\n", g_ticks);
        return 1;
    }
    printf("M16_MUTTER_GTK4_CLIENT: OK\n");
    fflush(stdout);
    return 0;
}
"""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--silt-source", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--silt-build", type=Path, default=None)
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=None)
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--save-disk", type=Path, default=None)
    ap.add_argument("--reuse-disk", type=Path, default=None)
    args = ap.parse_args()

    if args.silt_build is None:
        args.silt_build = args.silt_source / "build"
    if args.kernel is None:
        args.kernel = args.neva_source / "build-silt-external" / "neva.elf"

    sdk = args.silt_build / "sdk"
    sdk_cc = sdk / "bin" / "silt-cc"
    sdk_pc = sdk / "bin" / "silt-pkg-config"
    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    gtk_pc_flags = shlex.split(
        subprocess.check_output(
            [str(sdk_pc), "--cflags", "--libs", "gtk4"],
            text=True,
        ).strip()
    )
    wl_pc_flags = shlex.split(
        subprocess.check_output(
            [str(sdk_pc), "--cflags", "--libs", "wayland-client"],
            text=True,
        ).strip()
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        app_root = td_path / "app-root"
        (app_root / "bin").mkdir(parents=True)

        dl_src = td_path / "m16_dlopen.c"
        dl_src.write_text(DLOPEN_PROBE_C, encoding="utf-8")
        subprocess.run(
            [str(sdk_cc), "-O2", str(dl_src), "-o", str(app_root / "bin" / "m16-dlopen-probe")],
            check=True,
        )

        xdg_xml = sdk / "usr" / "share" / "wayland-protocols" / "stable" / "xdg-shell" / "xdg-shell.xml"
        xdg_h = td_path / "xdg-shell-client-protocol.h"
        xdg_c = td_path / "xdg-shell-protocol.c"
        subprocess.run(["wayland-scanner", "client-header", str(xdg_xml), str(xdg_h)], check=True)
        subprocess.run(["wayland-scanner", "public-code", str(xdg_xml), str(xdg_c)], check=True)

        wl_src = td_path / "m16_wl_client.c"
        wl_src.write_text(WL_CLIENT_C, encoding="utf-8")
        subprocess.run(
            [str(sdk_cc), "-O2", f"-I{td_path}", str(wl_src), str(xdg_c), *wl_pc_flags, "-o", str(app_root / "bin" / "m16-wl-client")],
            check=True,
        )

        gtk_src = td_path / "m16_gtk4_client.c"
        gtk_src.write_text(GTK4_CLIENT_C, encoding="utf-8")
        subprocess.run(
            [str(sdk_cc), "-O2", str(gtk_src), *gtk_pc_flags, "-o", str(app_root / "bin" / "m16-gtk4-client")],
            check=True,
        )

        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m16-mutter-probes",
                "version": "1.0.0",
                "release": 1,
                "summary": "M16 Mutter 51.2 and pre-deps verification probes",
                "license": "MIT",
                "requires": [
                    "mutter",
                    "mesa",
                    "gtk4",
                    "dbus",
                    "gsettings-desktop-schemas",
                ],
            },
            app_root,
            repo_dir / "m16-mutter-probes-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m16.img"
            if args.reuse_disk:
                shutil.copy2(args.reuse_disk, disk_img)
            else:
                build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=256)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m16.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M16_RMR", timeout=60)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M16_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M16_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M16_UPG", timeout=1800)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M16_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M16_UPD", timeout=180)
                    out = run_cmd(q, "/bin/pkg install -y m16-mutter-probes", "M16_INST", timeout=3600)
                    assert "committed" in out, out
                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M16_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                run_cmd(q, "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell", "M16_SCHEMAS", timeout=60)
                run_cmd(q, "mkdir -p /var/lib/shell/m16run && chmod 700 /var/lib/shell/m16run", "M16_DIR", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/m16run", "M16_ENV0", timeout=30)
                run_cmd(q, "export XDG_DATA_DIRS=/usr/share GSETTINGS_SCHEMA_DIR=/var/lib/shell", "M16_ENV1", timeout=30)
                run_cmd(q, "export GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1 GTK_A11Y=none", "M16_ENV2", timeout=30)
                run_cmd(q, "echo '#!/bin/sh' > /var/lib/shell/d.sh", "M16_D1", timeout=30)
                run_cmd(q, "echo 'exec /bin/dbus-daemon --session --nofork --nopidfile \\' >> /var/lib/shell/d.sh", "M16_D2", timeout=30)
                run_cmd(q, "echo '--address=unix:path=/var/lib/shell/dbus.sock' >> /var/lib/shell/d.sh", "M16_D3", timeout=30)
                run_cmd(q, "sh /var/lib/shell/d.sh >/var/lib/shell/d.log 2>&1 & DP=$!", "M16_DGO", timeout=30)
                run_cmd(q, "sleep 1 && export DBUS_SESSION_BUS_ADDRESS=unix:path=/var/lib/shell/dbus.sock", "M16_DBUS", timeout=30)

                run_cmd(q, "export MUTTER_DEBUG_DUMMY_MODE_SPECS=640x480 MESA_SHADER_CACHE_DISABLE=true", "M16_ENV3", timeout=30)
                run_cmd(q, "echo '#!/bin/sh' > /var/lib/shell/r.sh", "M16_R1", timeout=30)
                run_cmd(q, "echo 'exec /bin/mutter --wayland --headless \\' >> /var/lib/shell/r.sh", "M16_R2", timeout=30)
                run_cmd(q, "echo '--virtual-monitor 640x480 --wayland-display m16' >> /var/lib/shell/r.sh", "M16_R3", timeout=30)
                run_cmd(q, "sh /var/lib/shell/r.sh >/var/lib/shell/m.log 2>&1 & P=$!", "M16_GO", timeout=30)

                run_cmd(q, "echo 'i=0; while [ $i -lt 90 ]; do' > /var/lib/shell/w.sh", "M16_W1", timeout=30)
                run_cmd(q, "echo '[ -e /var/lib/shell/m16run/m16 ] && echo SOCK_READY && exit 0' >> /var/lib/shell/w.sh", "M16_W2", timeout=30)
                run_cmd(q, "echo 'i=$((i+1)); sleep 1; done' >> /var/lib/shell/w.sh", "M16_W3", timeout=30)
                sock_out = run_cmd(q, "sh /var/lib/shell/w.sh", "M16_WS", timeout=150)
                if "SOCK_READY" not in sock_out:
                    run_cmd(q, "cat /var/lib/shell/m.log", "M16_MLOG", timeout=30)
                    raise AssertionError(f"Mutter socket did not appear:\n{sock_out}")

                out2 = run_cmd(q, "WAYLAND_DISPLAY=m16 /bin/m16-wl-client", "M16_WL", timeout=120)
                if "M16_MUTTER_WAYLAND_CLIENT: OK" not in out2:
                    run_cmd(q, "tail -n 60 /var/lib/shell/m.log", "M16_MLOG_WL", timeout=30)
                    raise AssertionError(out2)

                run_cmd(q, "export GDK_BACKEND=wayland GSK_RENDERER=cairo GDK_DISABLE=gl,vulkan", "M16_ENV4", timeout=30)
                out3 = run_cmd(
                    q,
                    "WAYLAND_DISPLAY=m16 /bin/m16-gtk4-client",
                    "M16_GTK",
                    timeout=480,
                )
                if "M16_MUTTER_GTK4_CLIENT: OK" not in out3:
                    run_cmd(q, "tail -n 60 /var/lib/shell/m.log", "M16_MLOG_GTK", timeout=30)
                    raise AssertionError(out3)

                run_cmd(q, "kill $P $DP 2>/dev/null || true; wait $P 2>/dev/null || true", "M16_STOP", timeout=30)

                out1 = run_cmd(q, "/bin/m16-dlopen-probe", "M16_DL", timeout=180)
                assert "M16_LIBS_DLOPEN: OK" in out1, out1

                for pkg_name, tag in (
                    ("wayland-cursor", "M16_V1"),
                    ("at-spi2-core", "M16_V2"),
                    ("libei", "M16_V3"),
                    ("iso-codes", "M16_V4"),
                    ("libudev-zero", "M16_V5"),
                    ("libevdev", "M16_V6"),
                    ("mtdev", "M16_V7"),
                    ("libgudev", "M16_V8"),
                    ("colord", "M16_V9"),
                    ("libinput", "M16_V10"),
                    ("gnome-desktop", "M16_V11"),
                    ("mutter", "M16_V12"),
                ):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", tag, timeout=1200)
                    assert "OK" in vout, vout

                print("[m16] Mutter 51.2 Headless Wayland Compositor + Predeps PASSED")
            except Exception:
                log_p = td_path / "m16.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m16.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
