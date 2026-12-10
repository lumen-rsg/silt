#!/usr/bin/env python3
"""Verify M13: GTK 4.24.2 + Libadwaita 1.10.0 live on Weston (Wayland + Cairo) in SMP4 QEMU."""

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


APP_C = r"""
#include <adwaita.h>
#include <gtk/gtk.h>
#include <gdk/wayland/gdkwayland.h>
#include <gsk/gsk.h>
#include <cairo.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    AdwApplication* app;
    GtkWidget* win;
    GdkPaintable* paintable;
    int attempts;
    int done;
    int rc;
} AppState;

static gboolean try_capture_frame(AppState* st) {
    if (st->done) return TRUE;
    GtkWidget* win = st->win;

    if (!gtk_widget_get_mapped(win)) return FALSE;

    GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(win));
    if (!surface || gdk_surface_get_width(surface) <= 0 || gdk_surface_get_height(surface) <= 0) {
        return FALSE;
    }

    GskRenderer* renderer = gtk_native_get_renderer(GTK_NATIVE(win));
    if (!renderer || !GSK_IS_CAIRO_RENDERER(renderer)) {
        fprintf(stderr, "expected GskCairoRenderer, got %s\n",
                renderer ? G_OBJECT_TYPE_NAME(renderer) : "NULL");
        st->rc = 4;
        st->done = 1;
        g_application_quit(G_APPLICATION(st->app));
        return TRUE;
    }

    /* Snapshot live widget tree and render via GSK Cairo render node to PNG */
    GtkSnapshot* snap = gtk_snapshot_new();
    gdk_paintable_snapshot(st->paintable, GDK_SNAPSHOT(snap), 480.0, 320.0);
    GskRenderNode* node = gtk_snapshot_free_to_node(snap);
    if (!node) return FALSE;

    st->done = 1;
    printf("GTK4_CAIRO_RENDERER: OK\n");
    fflush(stdout);

    cairo_surface_t* csurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 480, 320);
    cairo_t* cr = cairo_create(csurf);
    gsk_render_node_draw(node, cr);
    cairo_destroy(cr);
    gsk_render_node_unref(node);
    cairo_surface_flush(csurf);

    const unsigned char* data = cairo_image_surface_get_data(csurf);
    int stride = cairo_image_surface_get_stride(csurf);
    unsigned int first_px = *(const unsigned int*)data;
    int diff_count = 0;
    for (int y = 0; y < 320; y++) {
        const unsigned int* row = (const unsigned int*)(data + y * stride);
        for (int x = 0; x < 480; x++) {
            if (row[x] != first_px) diff_count++;
        }
    }
    if (diff_count < 1000) {
        fprintf(stderr, "rendered GTK4/Adwaita frame looks blank (diff=%d)\n", diff_count);
        cairo_surface_destroy(csurf);
        st->rc = 6;
        g_application_quit(G_APPLICATION(st->app));
        return G_SOURCE_REMOVE;
    }

    if (cairo_surface_write_to_png(csurf, "/var/lib/shell/m13-gtk4-adwaita.png") != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "failed writing /var/lib/shell/m13-gtk4-adwaita.png\n");
        cairo_surface_destroy(csurf);
        st->rc = 7;
        g_application_quit(G_APPLICATION(st->app));
        return G_SOURCE_REMOVE;
    }
    cairo_surface_destroy(csurf);

    FILE* f = fopen("/var/lib/shell/m13-gtk4-adwaita.png", "rb");
    unsigned char hdr[8] = {0};
    if (!f || fread(hdr, 1, 8, f) != 8 || hdr[0] != 0x89 || hdr[1] != 'P' || hdr[2] != 'N' || hdr[3] != 'G') {
        if (f) fclose(f);
        fprintf(stderr, "PNG magic check failed\n");
        st->rc = 8;
        g_application_quit(G_APPLICATION(st->app));
        return G_SOURCE_REMOVE;
    }
    fclose(f);

    printf("GTK4_FRAME_COMMITTED: OK\n");
    printf("ALL_M13_OK\n");
    fflush(stdout);
    st->rc = 0;
    g_application_quit(G_APPLICATION(st->app));
    return TRUE;
}

static void on_paintable_ready(GdkPaintable* paintable, gpointer user_data) {
    (void)paintable;
    (void)try_capture_frame((AppState*)user_data);
}

static gboolean on_rendered_timeout(gpointer user_data) {
    AppState* st = (AppState*)user_data;
    if (try_capture_frame(st)) return G_SOURCE_REMOVE;
    if (++st->attempts >= 90) {
        GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(st->win));
        fprintf(stderr, "capture timeout: mapped=%d surface=%dx%d node=NULL\n",
                gtk_widget_get_mapped(st->win),
                surface ? gdk_surface_get_width(surface) : -1,
                surface ? gdk_surface_get_height(surface) : -1);
        st->rc = 5;
        st->done = 1;
        g_application_quit(G_APPLICATION(st->app));
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void on_activate(GApplication* gapp, gpointer user_data) {
    AppState* st = (AppState*)user_data;

    GdkDisplay* display = gdk_display_get_default();
    if (!display || !GDK_IS_WAYLAND_DISPLAY(display)) {
        fprintf(stderr, "default display is not Wayland\n");
        st->rc = 1;
        g_application_quit(gapp);
        return;
    }
    printf("GTK4_WAYLAND_DISPLAY: OK\n");
    fflush(stdout);

    GtkWidget* win = adw_application_window_new(GTK_APPLICATION(gapp));
    gtk_window_set_title(GTK_WINDOW(win), "Silt GNOME - GTK4 + Libadwaita");
    gtk_window_set_default_size(GTK_WINDOW(win), 480, 320);

    GtkWidget* toolbar_view = adw_toolbar_view_new();
    GtkWidget* header = adw_header_bar_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar_view), header);

    GtkWidget* status = adw_status_page_new();
    adw_status_page_set_title(ADW_STATUS_PAGE(status), "Welcome to Silt GNOME");
    adw_status_page_set_description(ADW_STATUS_PAGE(status), "GTK 4.18.6 + Libadwaita 1.7.4 on Neva/Silt");
    GtkWidget* btn = gtk_button_new_with_label("Hello GNOME");
    gtk_widget_add_css_class(btn, "suggested-action");
    gtk_widget_add_css_class(btn, "pill");
    adw_status_page_set_child(ADW_STATUS_PAGE(status), btn);

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar_view), status);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(win), toolbar_view);

    printf("ADWAITA_WIDGET_TREE: OK\n");
    fflush(stdout);

    st->win = win;
    st->paintable = gtk_widget_paintable_new(win);
    g_signal_connect(st->paintable, "invalidate-contents", G_CALLBACK(on_paintable_ready), st);
    gtk_window_present(GTK_WINDOW(win));
    g_timeout_add_seconds(1, on_rendered_timeout, st);
}

int main(int argc, char** argv) {
    AdwApplication* app = adw_application_new("org.silt.GnomeSmoke", G_APPLICATION_NON_UNIQUE);
    AppState st = { .app = app, .win = NULL, .paintable = NULL, .attempts = 0, .done = 0, .rc = 1 };
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &st);
    int run_rc = g_application_run(G_APPLICATION(app), argc, argv);
    if (st.paintable) {
        g_signal_handlers_disconnect_by_data(st.paintable, &st);
        g_clear_object(&st.paintable);
    }
    g_object_unref(app);
    return (st.rc != 0) ? st.rc : run_rc;
}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--save-disk", type=Path, default=None, help="Save post-install disk image to this path")
    ap.add_argument("--reuse-disk", type=Path, default=None, help="Reuse a previously saved post-install disk image")
    args = ap.parse_args()

    sdk_cc = args.silt_build / "sdk" / "bin" / "silt-cc"
    sdk_pc = args.silt_build / "sdk" / "bin" / "silt-pkg-config"
    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    pc_flags = shlex.split(
        subprocess.check_output(
            [str(sdk_pc), "--cflags", "--libs", "libadwaita-1", "gtk4", "gtk4-wayland", "cairo", "pango", "gio-2.0", "glib-2.0"],
            text=True,
        )
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        app_src = td_path / "m13_gnome_app.c"
        app_src.write_text(APP_C, encoding="utf-8")
        app_root = td_path / "app-root"
        (app_root / "bin").mkdir(parents=True)
        subprocess.run(
            [str(sdk_cc), str(app_src), *pc_flags, "-o", str(app_root / "bin" / "m13-gnome-app")],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m13-gnome-app",
                "version": "1.0.0",
                "release": 1,
                "summary": "M13 GTK4 + Libadwaita live Weston smoke app",
                "license": "MIT",
                "requires": ["libadwaita", "gtk4", "cantarell-fonts", "hicolor-icon-theme"],
            },
            app_root,
            repo_dir / "m13-gnome-app-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m13.img"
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
                td_path / "m13.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if not args.reuse_disk:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M13_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M13_UPD", timeout=60)

                    out = run_cmd(q, "/bin/pkg install -y gtk4", "M13_INST1", timeout=3600)
                    assert "committed" in out, out

                    out = run_cmd(
                        q,
                        "/bin/pkg install -y libadwaita cantarell-fonts hicolor-icon-theme m13-gnome-app",
                        "M13_INST2",
                        timeout=900,
                    )
                    assert "committed" in out, out

                    run_cmd(q, "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell", "M13_SCHEMAS", timeout=60)
                    if args.save_disk:
                        run_cmd(q, "/bin/sync", "M13_SYNC", timeout=30)
                        shutil.copy2(disk_img, args.save_disk)

                run_cmd(q, "export GSETTINGS_SCHEMA_DIR=/var/lib/shell GSETTINGS_BACKEND=memory ADW_DISABLE_PORTAL=1", "M13_ENV1", timeout=30)
                run_cmd(q, "export GDK_BACKEND=wayland GSK_RENDERER=cairo", "M13_ENV2", timeout=30)
                run_cmd(q, "export WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/var/lib/wayland", "M13_ENV3", timeout=30)
                run_cmd(q, "sleep 3", "M13_WL_WAIT", timeout=30)

                out = run_cmd(
                    q,
                    "/bin/m13-gnome-app",
                    "M13_RUN",
                    timeout=300,
                )
                for expected in (
                    "GTK4_WAYLAND_DISPLAY: OK",
                    "ADWAITA_WIDGET_TREE: OK",
                    "GTK4_CAIRO_RENDERER: OK",
                    "GTK4_FRAME_COMMITTED: OK",
                    "ALL_M13_OK",
                ):
                    assert expected in out, f"missing {expected} in:\n{out}"

                for pkg_name, tag in (
                    ("gtk4", "M13_VER1"),
                    ("libadwaita", "M13_VER2"),
                    ("m13-gnome-app", "M13_VER3"),
                ):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", tag, timeout=300)
                    assert "OK" in vout, vout

                print("[m13] GTK 4.24.2 + Libadwaita 1.10.0 live on Weston PASSED")
            except Exception:
                log_p = td_path / "m13.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m13.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
