#!/usr/bin/env python3
"""Verify M12c: gdk-pixbuf (builtin PNG + JPEG), graphene, and libepoxy in SMP4 QEMU."""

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
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <graphene.h>
#include <graphene-gobject.h>
#include <epoxy/gl.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int test_pixbuf_png(void) {
    const int W = 32;
    const int H = 24;
    GdkPixbuf* pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, W, H);
    if (!pb) return -1;

    int rs = gdk_pixbuf_get_rowstride(pb);
    guchar* px = gdk_pixbuf_get_pixels(pb);
    for (int y = 0; y < H; y++) {
        guchar* row = px + y * rs;
        for (int x = 0; x < W; x++) {
            row[x * 4 + 0] = (guchar)(x * 7);
            row[x * 4 + 1] = (guchar)(y * 10);
            row[x * 4 + 2] = (guchar)((x + y) * 4);
            row[x * 4 + 3] = 255;
        }
    }

    GError* err = NULL;
    if (!gdk_pixbuf_save(pb, "/tmp/m12c.png", "png", &err, NULL)) {
        fprintf(stderr, "gdk_pixbuf_save(png) failed: %s\n", err ? err->message : "unknown");
        return -1;
    }
    g_object_unref(pb);

    GdkPixbuf* loaded = gdk_pixbuf_new_from_file("/tmp/m12c.png", &err);
    if (!loaded) {
        fprintf(stderr, "gdk_pixbuf_new_from_file(png) failed: %s\n", err ? err->message : "unknown");
        return -1;
    }
    if (gdk_pixbuf_get_width(loaded) != W || gdk_pixbuf_get_height(loaded) != H) {
        fprintf(stderr, "png dimension mismatch\n");
        return -1;
    }
    const guchar* lpx = gdk_pixbuf_get_pixels(loaded);
    int lrs = gdk_pixbuf_get_rowstride(loaded);
    const guchar* p = lpx + 10 * lrs + 15 * 4;
    if (p[0] != 15 * 7 || p[1] != 10 * 10 || p[2] != (15 + 10) * 4 || p[3] != 255) {
        fprintf(stderr, "png pixel mismatch: (%u,%u,%u,%u)\n", p[0], p[1], p[2], p[3]);
        return -1;
    }
    g_object_unref(loaded);
    printf("GDK_PIXBUF_PNG: OK\n");
    return 0;
}

static int test_pixbuf_jpeg(void) {
    const int W = 32;
    const int H = 24;
    GdkPixbuf* pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, W, H);
    if (!pb) return -1;

    int rs = gdk_pixbuf_get_rowstride(pb);
    guchar* px = gdk_pixbuf_get_pixels(pb);
    for (int y = 0; y < H; y++) {
        guchar* row = px + y * rs;
        for (int x = 0; x < W; x++) {
            row[x * 3 + 0] = 200;
            row[x * 3 + 1] = 80;
            row[x * 3 + 2] = 40;
        }
    }

    GError* err = NULL;
    if (!gdk_pixbuf_save(pb, "/tmp/m12c.jpg", "jpeg", &err, "quality", "95", NULL)) {
        fprintf(stderr, "gdk_pixbuf_save(jpeg) failed: %s\n", err ? err->message : "unknown");
        return -1;
    }
    g_object_unref(pb);

    GdkPixbuf* loaded = gdk_pixbuf_new_from_file("/tmp/m12c.jpg", &err);
    if (!loaded) {
        fprintf(stderr, "gdk_pixbuf_new_from_file(jpeg) failed: %s\n", err ? err->message : "unknown");
        return -1;
    }
    if (gdk_pixbuf_get_width(loaded) != W || gdk_pixbuf_get_height(loaded) != H) {
        fprintf(stderr, "jpeg dimension mismatch\n");
        return -1;
    }
    const guchar* lpx = gdk_pixbuf_get_pixels(loaded);
    int lrs = gdk_pixbuf_get_rowstride(loaded);
    const guchar* p = lpx + 12 * lrs + 16 * 3;
    if (abs((int)p[0] - 200) > 15 || abs((int)p[1] - 80) > 15 || abs((int)p[2] - 40) > 15) {
        fprintf(stderr, "jpeg pixel mismatch: (%u,%u,%u)\n", p[0], p[1], p[2]);
        return -1;
    }
    g_object_unref(loaded);
    printf("GDK_PIXBUF_JPEG: OK\n");
    return 0;
}

static int test_graphene(void) {
    if (GRAPHENE_TYPE_MATRIX == G_TYPE_INVALID) {
        fprintf(stderr, "GRAPHENE_TYPE_MATRIX invalid\n");
        return -1;
    }

    graphene_matrix_t m;
    graphene_matrix_init_identity(&m);
    graphene_matrix_scale(&m, 2.0f, 3.0f, 1.0f);
    graphene_point3d_t delta;
    graphene_point3d_init(&delta, 10.0f, 20.0f, 0.0f);
    graphene_matrix_translate(&m, &delta);

    graphene_point3d_t pt;
    graphene_point3d_init(&pt, 5.0f, 4.0f, 0.0f);
    graphene_point3d_t out;
    graphene_matrix_transform_point3d(&m, &pt, &out);
    if (fabsf(out.x - 20.0f) > 0.01f || fabsf(out.y - 32.0f) > 0.01f) {
        fprintf(stderr, "graphene transform mismatch: (%f, %f, %f)\n", out.x, out.y, out.z);
        return -1;
    }
    printf("GRAPHENE: OK\n");
    return 0;
}

static int test_libepoxy(void) {
    /* Without Mesa/GLES installed yet, exercise libepoxy's non-GL helper API and symbol lookup. */
    if (!epoxy_extension_in_string("GL_ARB_multitexture GL_EXT_framebuffer_object", "GL_EXT_framebuffer_object")) {
        fprintf(stderr, "epoxy_extension_in_string positive check failed\n");
        return -1;
    }
    if (epoxy_extension_in_string("GL_ARB_multitexture GL_EXT_framebuffer_object", "GL_NONEXISTENT")) {
        fprintf(stderr, "epoxy_extension_in_string negative check failed\n");
        return -1;
    }
    void* h = dlopen("/lib/libepoxy.so.0", RTLD_LAZY);
    if (!h || !dlsym(h, "epoxy_gl_version")) {
        fprintf(stderr, "libepoxy.so.0 symbol lookup failed\n");
        return -1;
    }
    dlclose(h);
    printf("LIBEPOXY: OK\n");
    return 0;
}

int main(void) {
    if (test_pixbuf_png() != 0) return 1;
    if (test_pixbuf_jpeg() != 0) return 2;
    if (test_graphene() != 0) return 3;
    if (test_libepoxy() != 0) return 4;
    printf("ALL_M12C_OK\n");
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
            [str(sdk_pc), "--cflags", "--libs", "gdk-pixbuf-2.0", "graphene-gobject-1.0", "epoxy", "gobject-2.0", "glib-2.0"],
            text=True,
        )
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        smoke_src = td_path / "m12c_smoke.c"
        smoke_src.write_text(SMOKE_C, encoding="utf-8")
        smoke_root = td_path / "smoke-root"
        (smoke_root / "bin").mkdir(parents=True)
        subprocess.run(
            [str(sdk_cc), str(smoke_src), *pc_flags, "-o", str(smoke_root / "bin" / "m12c-smoke")],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m12c-smoke",
                "version": "1.0.0",
                "release": 1,
                "summary": "M12c gdk-pixbuf + graphene + libepoxy smoke test",
                "license": "MIT",
                "requires": ["gdk-pixbuf", "graphene", "libepoxy"],
            },
            smoke_root,
            repo_dir / "m12c-smoke-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m12c.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=128)
            q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                                pick_free_port(), td_path / "m12c.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=180):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M12C_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M12C_UPD", timeout=60)
                out = run_cmd(q, "/bin/pkg install -y m12c-smoke", "M12C_INST", timeout=720)
                assert "committed" in out, out

                out = run_cmd(q, "/bin/m12c-smoke", "M12C_SMOKE", timeout=180)
                for expected in (
                    "GDK_PIXBUF_PNG: OK",
                    "GDK_PIXBUF_JPEG: OK",
                    "GRAPHENE: OK",
                    "LIBEPOXY: OK",
                    "ALL_M12C_OK",
                ):
                    assert expected in out, f"missing {expected} in:\n{out}"

                for pkg_name in ("m12c-smoke", "gdk-pixbuf", "graphene", "libepoxy"):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", f"M12C_VER_{pkg_name}", timeout=60)
                    assert "OK" in vout, vout

                print("[m12c] All gdk-pixbuf, graphene & libepoxy checks PASSED")
            except Exception:
                log_p = td_path / "m12c.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m12c.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
