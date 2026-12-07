#!/usr/bin/env python3
"""Verify M11c: GLib 2 (core, GObject, GThread/GMainLoop, GIO/GDBus) and D-Bus (dbus-daemon + libdbus) in SMP4 QEMU."""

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


SMOKE_C = r"""
#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>
#include <dbus/dbus.h>
#include <stdio.h>
#include <string.h>

/* 1. GLib core: GRegex, GHashTable, GVariant */
static int test_glib_core(void) {
    GError* err = NULL;
    GRegex* re = g_regex_new("^silt-([0-9]+)$", 0, 0, &err);
    if (!re || err) return -1;
    GMatchInfo* mi = NULL;
    if (!g_regex_match(re, "silt-45", 0, &mi)) return -1;
    gchar* cap = g_match_info_fetch(mi, 1);
    if (!cap || strcmp(cap, "45") != 0) return -1;
    g_free(cap);
    g_match_info_free(mi);
    g_regex_unref(re);

    GHashTable* ht = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_insert(ht, g_strdup("gnome"), GINT_TO_POINTER(51));
    if (GPOINTER_TO_INT(g_hash_table_lookup(ht, "gnome")) != 51) return -1;
    g_hash_table_destroy(ht);

    GVariant* v = g_variant_new("(si)", "silt", 45);
    const gchar* s = NULL;
    gint32 n = 0;
    g_variant_get(v, "(&si)", &s, &n);
    if (!s || strcmp(s, "silt") != 0 || n != 45) return -1;
    g_variant_unref(v);

    printf("GLIB_CORE: OK\n");
    return 0;
}

/* 2. GObject subclass with property and signal */
typedef struct {
    GObject parent_instance;
    gint count;
} M11cDemo;

typedef struct {
    GObjectClass parent_class;
} M11cDemoClass;

G_DEFINE_TYPE(M11cDemo, m11c_demo, G_TYPE_OBJECT)

enum { PROP_0, PROP_COUNT, N_PROPS };
static GParamSpec* demo_props[N_PROPS];
static guint pinged_signal = 0;

static void m11c_demo_set_property(GObject* obj, guint prop_id, const GValue* val, GParamSpec* pspec) {
    M11cDemo* self = (M11cDemo*)obj;
    if (prop_id == PROP_COUNT) self->count = g_value_get_int(val);
    else G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, prop_id, pspec);
}

static void m11c_demo_get_property(GObject* obj, guint prop_id, GValue* val, GParamSpec* pspec) {
    M11cDemo* self = (M11cDemo*)obj;
    if (prop_id == PROP_COUNT) g_value_set_int(val, self->count);
    else G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, prop_id, pspec);
}

static void m11c_demo_class_init(M11cDemoClass* klass) {
    GObjectClass* oc = G_OBJECT_CLASS(klass);
    oc->set_property = m11c_demo_set_property;
    oc->get_property = m11c_demo_get_property;
    demo_props[PROP_COUNT] = g_param_spec_int("count", "Count", "Demo count", 0, 1000, 0, G_PARAM_READWRITE);
    g_object_class_install_properties(oc, N_PROPS, demo_props);
    pinged_signal = g_signal_new("pinged", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_INT);
}

static void m11c_demo_init(M11cDemo* self) {
    self->count = 0;
}

static void on_pinged(M11cDemo* demo, gint val, gpointer user_data) {
    (void)demo;
    gint* out = (gint*)user_data;
    *out = val;
}

static int test_gobject(void) {
    M11cDemo* d = g_object_new(m11c_demo_get_type(), "count", 7, NULL);
    gint c = 0;
    g_object_get(d, "count", &c, NULL);
    if (c != 7) return -1;
    gint sig_val = 0;
    g_signal_connect(d, "pinged", G_CALLBACK(on_pinged), &sig_val);
    g_signal_emit(d, pinged_signal, 0, 99);
    g_object_unref(d);
    if (sig_val != 99) return -1;
    printf("GOBJECT: OK\n");
    return 0;
}

/* 3. GThread + GMainLoop + g_idle_add */
typedef struct {
    GMainLoop* loop;
    gboolean idle_ran;
} ThreadCtx;

static gboolean on_idle_quit(gpointer data) {
    ThreadCtx* ctx = (ThreadCtx*)data;
    ctx->idle_ran = TRUE;
    g_main_loop_quit(ctx->loop);
    return G_SOURCE_REMOVE;
}

static gpointer worker_fn(gpointer data) {
    g_usleep(20000);
    g_idle_add(on_idle_quit, data);
    return NULL;
}

static int test_glib_thread_mainloop(void) {
    ThreadCtx ctx = { .loop = g_main_loop_new(NULL, FALSE), .idle_ran = FALSE };
    GThread* th = g_thread_new("m11c-worker", worker_fn, &ctx);
    g_main_loop_run(ctx.loop);
    g_thread_join(th);
    g_main_loop_unref(ctx.loop);
    if (!ctx.idle_ran) return -1;
    printf("GLIB_THREAD_MAINLOOP: OK\n");
    return 0;
}

/* 4. libdbus live session bus roundtrip */
static int test_libdbus_live(void) {
    DBusError err;
    dbus_error_init(&err);
    DBusConnection* conn = dbus_bus_get(DBUS_BUS_SESSION, &err);
    if (!conn || dbus_error_is_set(&err)) {
        fprintf(stderr, "libdbus connect failed: %s\n", err.message ? err.message : "unknown");
        return -1;
    }
    DBusMessage* msg = dbus_message_new_method_call(
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetId");
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(conn, msg, 5000, &err);
    dbus_message_unref(msg);
    if (!reply || dbus_error_is_set(&err)) {
        fprintf(stderr, "libdbus GetId failed: %s\n", err.message ? err.message : "unknown");
        return -1;
    }
    const char* bus_id = NULL;
    if (!dbus_message_get_args(reply, &err, DBUS_TYPE_STRING, &bus_id, DBUS_TYPE_INVALID) || !bus_id || !*bus_id) {
        return -1;
    }
    dbus_message_unref(reply);
    dbus_connection_unref(conn);
    printf("LIBDBUS_LIVE: OK\n");
    return 0;
}

/* 5. GIO GDBus live session bus roundtrip */
static int test_gdbus_live(void) {
    GError* err = NULL;
    GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn || err) {
        fprintf(stderr, "gdbus connect failed: %s\n", err ? err->message : "unknown");
        return -1;
    }
    GVariant* res = g_dbus_connection_call_sync(
        conn, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListNames", NULL, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    if (!res || err) {
        fprintf(stderr, "gdbus ListNames failed: %s\n", err ? err->message : "unknown");
        return -1;
    }
    GVariantIter* iter = NULL;
    g_variant_get(res, "(as)", &iter);
    const gchar* name = NULL;
    gboolean found = FALSE;
    while (g_variant_iter_loop(iter, "&s", &name)) {
        if (g_strcmp0(name, "org.freedesktop.DBus") == 0) found = TRUE;
    }
    g_variant_iter_free(iter);
    g_variant_unref(res);
    g_object_unref(conn);
    if (!found) return -1;
    printf("GDBUS_LIVE: OK\n");
    return 0;
}

int main(void) {
    if (test_glib_core() != 0) return 1;
    if (test_gobject() != 0) return 2;
    if (test_glib_thread_mainloop() != 0) return 3;
    if (test_libdbus_live() != 0) return 4;
    if (test_gdbus_live() != 0) return 5;
    printf("ALL_M11C_OK\n");
    return 0;
}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    args = ap.parse_args()

    sdk_cc = args.silt_build / "sdk" / "bin" / "silt-cc"
    sdk_pc = args.silt_build / "sdk" / "bin" / "silt-pkg-config"
    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    pc_flags = shlex.split(
        subprocess.check_output(
            [str(sdk_pc), "--cflags", "--libs", "glib-2.0", "gobject-2.0", "gmodule-2.0", "gio-2.0", "dbus-1"],
            text=True,
        )
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        smoke_src = td_path / "m11c_smoke.c"
        smoke_src.write_text(SMOKE_C, encoding="utf-8")
        smoke_root = td_path / "smoke-root"
        (smoke_root / "bin").mkdir(parents=True)
        subprocess.run(
            [str(sdk_cc), str(smoke_src), *pc_flags, "-o", str(smoke_root / "bin" / "m11c-smoke")],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m11c-smoke",
                "version": "1.0.0",
                "release": 1,
                "summary": "M11c GLib 2 + D-Bus smoke test binary",
                "license": "MIT",
                "requires": ["glib2", "dbus"],
            },
            smoke_root,
            repo_dir / "m11c-smoke-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m11c.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=128)
            q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                                pick_free_port(), td_path / "m11c.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M11C_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M11C_UPD", timeout=60)
                out = run_cmd(q, "/bin/pkg install -y m11c-smoke", "M11C_INST", timeout=360)
                assert "committed" in out, out

                run_cmd(
                    q,
                    "/bin/dbus-daemon --session --address=unix:path=/tmp/dbus-m11c.sock --nopidfile & sleep 1",
                    "M11C_DBUS_START",
                    timeout=30,
                )
                out = run_cmd(
                    q,
                    "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-m11c.sock /bin/m11c-smoke",
                    "M11C_SMOKE",
                    timeout=45,
                )
                for expected in (
                    "GLIB_CORE: OK",
                    "GOBJECT: OK",
                    "GLIB_THREAD_MAINLOOP: OK",
                    "LIBDBUS_LIVE: OK",
                    "GDBUS_LIVE: OK",
                    "ALL_M11C_OK",
                ):
                    assert expected in out, f"missing {expected} in:\n{out}"

                out = run_cmd(q, "/bin/pkg verify", "M11C_VER", timeout=120)
                assert "OK" in out, out

                print("[m11c] All GLib 2 & D-Bus checks PASSED")
            except Exception:
                log_p = td_path / "m11c.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m11c.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
