#!/usr/bin/env python3
"""Verify M14: GNOME 48 session plumbing (D-Bus, dconf, MIME, Adwaita icons, GtkSourceView 5, libspelling)
and upstream GNOME 48 Core Apps (gnome-font-viewer, gnome-text-editor) live on Weston in SMP4 QEMU."""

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
#include <gtksourceview/gtksource.h>
#include <libspelling.h>
#include <json-glib/json-glib.h>
#include <gio/gio.h>
#include <gsk/gsk.h>
#include <cairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    AdwApplication* app;
    GtkWidget* win;
    GdkPaintable* paintable;
    int attempts;
    int done;
    int rc;
} AppState;

static int verify_mime_and_json(void) {
    gboolean uncertain = FALSE;
    gchar* ctype = g_content_type_guess("hello.c", NULL, 0, &uncertain);
    gchar* jtype = g_content_type_guess("hello.json", NULL, 0, &uncertain);
    if (!ctype || !g_content_type_equals(ctype, "text/x-csrc")) {
        fprintf(stderr, "unexpected MIME for hello.c: %s\n", ctype ? ctype : "NULL");
        g_free(ctype);
        g_free(jtype);
        return -1;
    }
    if (!jtype || !g_content_type_equals(jtype, "application/json")) {
        fprintf(stderr, "unexpected MIME for hello.json: %s\n", jtype ? jtype : "NULL");
        g_free(ctype);
        g_free(jtype);
        return -1;
    }
    g_free(ctype);
    g_free(jtype);
    printf("M14_MIME_DB: OK\n");
    fflush(stdout);

    JsonParser* parser = json_parser_new();
    GError* err = NULL;
    if (!json_parser_load_from_data(parser, "{\"desktop\":\"GNOME\",\"version\":48}", -1, &err)) {
        fprintf(stderr, "json-glib parse error: %s\n", err ? err->message : "unknown");
        if (err) g_error_free(err);
        g_object_unref(parser);
        return -1;
    }
    JsonNode* root = json_parser_get_root(parser);
    JsonObject* obj = json_node_get_object(root);
    const gchar* desktop = json_object_get_string_member(obj, "desktop");
    gint64 ver = json_object_get_int_member(obj, "version");
    if (!desktop || strcmp(desktop, "GNOME") != 0 || ver != 48) {
        fprintf(stderr, "json-glib unexpected values\n");
        g_object_unref(parser);
        return -1;
    }
    g_object_unref(parser);
    printf("M14_JSON_GLIB: OK\n");
    fflush(stdout);
    return 0;
}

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

    GtkSnapshot* snap = gtk_snapshot_new();
    gdk_paintable_snapshot(st->paintable, GDK_SNAPSHOT(snap), 560.0, 360.0);
    GskRenderNode* node = gtk_snapshot_free_to_node(snap);
    if (!node) return FALSE;

    st->done = 1;

    cairo_surface_t* csurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 560, 360);
    cairo_t* cr = cairo_create(csurf);
    gsk_render_node_draw(node, cr);
    cairo_destroy(cr);
    gsk_render_node_unref(node);
    cairo_surface_flush(csurf);

    const unsigned char* data = cairo_image_surface_get_data(csurf);
    int stride = cairo_image_surface_get_stride(csurf);
    unsigned int first_px = *(const unsigned int*)data;
    int diff_count = 0;
    for (int y = 0; y < 360; y++) {
        const unsigned int* row = (const unsigned int*)(data + y * stride);
        for (int x = 0; x < 560; x++) {
            if (row[x] != first_px) diff_count++;
        }
    }
    if (diff_count < 1000) {
        fprintf(stderr, "rendered GtkSourceView frame looks blank (diff=%d)\n", diff_count);
        cairo_surface_destroy(csurf);
        st->rc = 6;
        g_application_quit(G_APPLICATION(st->app));
        return TRUE;
    }

    if (cairo_surface_write_to_png(csurf, "/var/lib/shell/m14-gtksourceview.png") != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "failed writing /var/lib/shell/m14-gtksourceview.png\n");
        cairo_surface_destroy(csurf);
        st->rc = 7;
        g_application_quit(G_APPLICATION(st->app));
        return TRUE;
    }
    cairo_surface_destroy(csurf);

    printf("M14_GTKSOURCEVIEW_RENDER: OK\n");
    printf("ALL_M14_PLUMBING_OK\n");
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
        fprintf(stderr, "capture timeout (mapped=%d)\n", gtk_widget_get_mapped(st->win));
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

    GDBusConnection* bus = g_application_get_dbus_connection(gapp);
    if (!bus || g_dbus_connection_is_closed(bus)) {
        fprintf(stderr, "expected live D-Bus session bus for unique AdwApplication\n");
        st->rc = 10;
        g_application_quit(gapp);
        return;
    }
    printf("M14_UNIQUE_APP_DBUS: OK\n");
    fflush(stdout);

    if (verify_mime_and_json() != 0) {
        st->rc = 11;
        g_application_quit(gapp);
        return;
    }

    GtkIconTheme* theme = gtk_icon_theme_get_for_display(display);
    g_object_set(gtk_settings_get_for_display(display), "gtk-icon-theme-name", "Adwaita", NULL);
    if (!gtk_icon_theme_has_icon(theme, "document-open-symbolic")) {
        fprintf(stderr, "Adwaita icon document-open-symbolic missing\n");
        st->rc = 12;
        g_application_quit(gapp);
        return;
    }
    printf("M14_ADWAITA_ICONS: OK\n");
    fflush(stdout);

    GtkSourceLanguageManager* lm = gtk_source_language_manager_get_default();
    GtkSourceLanguage* c_lang = gtk_source_language_manager_get_language(lm, "c");
    if (!c_lang) {
        fprintf(stderr, "GtkSourceView C language spec missing\n");
        st->rc = 13;
        g_application_quit(gapp);
        return;
    }

    SpellingChecker* checker = spelling_checker_get_default();
    if (!checker) {
        fprintf(stderr, "libspelling default checker NULL\n");
        st->rc = 14;
        g_application_quit(gapp);
        return;
    }

    GtkSourceBuffer* sbuf = gtk_source_buffer_new_with_language(c_lang);
    gtk_text_buffer_set_text(GTK_TEXT_BUFFER(sbuf), "#include <adwaita.h>\nint main(void) { return 0; }\n", -1);
    GtkWidget* sview = gtk_source_view_new_with_buffer(sbuf);
    gtk_source_view_set_show_line_numbers(GTK_SOURCE_VIEW(sview), TRUE);

    GtkWidget* win = adw_application_window_new(GTK_APPLICATION(gapp));
    gtk_window_set_title(GTK_WINDOW(win), "Silt GNOME 48 - GtkSourceView");
    gtk_window_set_default_size(GTK_WINDOW(win), 560, 360);

    GtkWidget* tv = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), adw_header_bar_new());
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), sview);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(win), tv);

    st->win = win;
    st->paintable = gtk_widget_paintable_new(win);
    g_signal_connect(st->paintable, "invalidate-contents", G_CALLBACK(on_paintable_ready), st);
    gtk_window_present(GTK_WINDOW(win));
    g_timeout_add_seconds(1, on_rendered_timeout, st);
}

int main(int argc, char** argv) {
    gtk_source_init();
    spelling_init();
    AdwApplication* app = adw_application_new("org.silt.M14Plumbing", G_APPLICATION_DEFAULT_FLAGS);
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
            [
                str(sdk_pc),
                "--cflags",
                "--libs",
                "libadwaita-1",
                "gtksourceview-5",
                "libspelling-1",
                "json-glib-1.0",
                "gtk4",
                "gtk4-wayland",
                "cairo",
                "gio-2.0",
                "glib-2.0",
            ],
            text=True,
        )
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        app_src = td_path / "m14_plumbing.c"
        app_src.write_text(APP_C, encoding="utf-8")
        app_root = td_path / "app-root"
        (app_root / "bin").mkdir(parents=True)
        subprocess.run(
            [str(sdk_cc), str(app_src), *pc_flags, "-o", str(app_root / "bin" / "m14-gnome-plumbing")],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m14-gnome-plumbing",
                "version": "1.0.0",
                "release": 1,
                "summary": "M14 GNOME 48 session plumbing smoke app",
                "license": "MIT",
                "requires": [
                    "libadwaita",
                    "gtksourceview",
                    "libspelling",
                    "json-glib",
                    "shared-mime-info",
                    "adwaita-icon-theme",
                    "dconf",
                    "cantarell-fonts",
                ],
            },
            app_root,
            repo_dir / "m14-gnome-plumbing-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m14.img"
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
                td_path / "m14.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if not args.reuse_disk:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M14_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M14_UPD", timeout=60)

                    out = run_cmd(q, "/bin/pkg install -y gtk4", "M14_INST1", timeout=3600)
                    assert "committed" in out, out

                    out = run_cmd(q, "/bin/pkg install -y json-glib dconf", "M14_INST2A", timeout=1800)
                    assert "committed" in out, out

                    out = run_cmd(q, "/bin/pkg install -y shared-mime-info", "M14_INST2B", timeout=3600)
                    assert "committed" in out, out

                    out = run_cmd(q, "/bin/pkg install -y adwaita-icon-theme", "M14_INST2C", timeout=3600)
                    assert "committed" in out, out

                    out = run_cmd(q, "/bin/pkg install -y gnome-text-editor gnome-font-viewer m14-gnome-plumbing", "M14_INST3", timeout=1800)
                    assert "committed" in out, out

                    run_cmd(q, "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell", "M14_SCHEMAS", timeout=60)
                    if args.save_disk:
                        run_cmd(q, "/bin/sync", "M14_SYNC", timeout=30)
                        shutil.copy2(disk_img, args.save_disk)

                run_cmd(q, "mkdir -p /var/lib/shell/config /var/lib/shell/cache /var/lib/shell/run && chmod 700 /var/lib/shell/run", "M14_CFGDIR", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_CONFIG_HOME=/var/lib/shell/config XDG_CACHE_HOME=/var/lib/shell/cache", "M14_ENV0", timeout=30)
                run_cmd(q, "export XDG_RUNTIME_DIR=/var/lib/shell/run XDG_DATA_DIRS=/usr/share", "M14_ENV1", timeout=30)
                run_cmd(q, "export GSETTINGS_SCHEMA_DIR=/var/lib/shell ADW_DISABLE_PORTAL=1 GTK_A11Y=none", "M14_ENV2", timeout=30)
                run_cmd(q, "export GDK_BACKEND=wayland GSK_RENDERER=cairo WAYLAND_DISPLAY=/var/lib/wayland/wayland-0", "M14_ENV3", timeout=30)
                run_cmd(
                    q,
                    "/bin/dbus-daemon --session --address=unix:path=/var/lib/shell/run/bus --nopidfile & sleep 1",
                    "M14_DBUS",
                    timeout=30,
                )
                run_cmd(q, "export DBUS_SESSION_BUS_ADDRESS=unix:path=/var/lib/shell/run/bus", "M14_ENV4", timeout=30)
                run_cmd(q, "sleep 3", "M14_WL_WAIT", timeout=30)

                # 1. Persistent dconf across processes
                run_cmd(q, "/bin/dconf write /org/gnome/TextEditor/tab-width 4", "M14_DCONF_W", timeout=60)
                dout = run_cmd(q, "/bin/dconf read /org/gnome/TextEditor/tab-width", "M14_DCONF_R", timeout=60)
                assert "4" in dout, dout
                print("[m14] M14_DCONF_PERSIST: OK")

                # 2. Plumbing smoke app (unique AdwApplication + D-Bus + MIME + json-glib + Adwaita + GtkSourceView)
                out = run_cmd(q, "/bin/m14-gnome-plumbing", "M14_PLUMB", timeout=900)
                for expected in (
                    "M14_UNIQUE_APP_DBUS: OK",
                    "M14_MIME_DB: OK",
                    "M14_JSON_GLIB: OK",
                    "M14_ADWAITA_ICONS: OK",
                    "M14_GTKSOURCEVIEW_RENDER: OK",
                    "ALL_M14_PLUMBING_OK",
                ):
                    assert expected in out, f"missing {expected} in:\n{out}"

                # 3. Upstream GNOME 48 Core Apps version + live D-Bus/Wayland launch
                fv = run_cmd(q, "/bin/gnome-font-viewer --version", "M14_FV_VER", timeout=60)
                assert "48.0" in fv, fv
                te = run_cmd(q, "/bin/gnome-text-editor --version", "M14_TE_VER", timeout=60)
                assert "48.3" in te, te

                run_cmd(q, "printf 'int main(void) { return 0; }\\n' > /var/lib/shell/hello.c", "M14_HELLO", timeout=30)
                run_cmd(q, "/bin/gnome-text-editor --new-window /var/lib/shell/hello.c & TE_PID=$!", "M14_TE_RUN", timeout=30)
                run_cmd(q, "D=org.freedesktop.DBus P=/org/freedesktop/DBus", "M14_D1", timeout=30)
                run_cmd(q, "M=$D.NameHasOwner N=org.gnome.TextEditor", "M14_D2", timeout=30)
                dbus_chk = "TE_TIMEOUT"
                for step in range(96):
                    out_step = run_cmd(
                        q,
                        "/bin/gdbus call -e -d $D -o $P -m $M $N",
                        f"T{step}",
                        timeout=60,
                    )
                    if "(true,)" in out_step:
                        dbus_chk = "TE_DBUS_OK"
                        break
                    alive = run_cmd(q, "kill -0 $TE_PID 2>/dev/null && echo UP || echo DOWN", f"A{step}", timeout=30)
                    if any(ln.strip() == "DOWN" for ln in alive.splitlines()):
                        dbus_chk = "TE_EXITED_EARLY"
                        break
                    run_cmd(q, "sleep 5", f"S{step}", timeout=30)
                assert "TE_DBUS_OK" in dbus_chk, dbus_chk
                run_cmd(q, "kill $TE_PID 2>/dev/null || true; wait $TE_PID 2>/dev/null || true", "M14_TE_KILL", timeout=30)

                for pkg_name, tag in (
                    ("json-glib", "M14_V1"),
                    ("shared-mime-info", "M14_V2"),
                    ("adwaita-icon-theme", "M14_V3"),
                    ("dconf", "M14_V4"),
                    ("gtksourceview", "M14_V5"),
                    ("libspelling", "M14_V6"),
                    ("gnome-font-viewer", "M14_V7"),
                    ("gnome-text-editor", "M14_V8"),
                ):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", tag, timeout=1200)
                    assert "OK" in vout, vout

                print("[m14] GNOME 48 Session Plumbing & Core Apps PASSED")
            except Exception:
                log_p = td_path / "m14.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m14.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
