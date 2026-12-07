#!/usr/bin/env python3
"""Verify M12b: FriBidi, HarfBuzz, and Pango (Cairo/FT2) in SMP4 QEMU."""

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
#include <fribidi.h>
#include <hb.h>
#include <pango/pangocairo.h>
#include <cairo.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_fribidi(void) {
    /* "Hello שלום" (Latin + Hebrew RTL) */
    const char* utf8 = "Hello \xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";
    FriBidiChar logical[64];
    FriBidiChar visual[64];
    FriBidiStrIndex n = fribidi_charset_to_unicode(
        FRIBIDI_CHAR_SET_UTF8, utf8, (FriBidiStrIndex)strlen(utf8), logical);
    if (n <= 0 || n >= 64) {
        fprintf(stderr, "fribidi_utf8_to_unicode failed: %d\n", (int)n);
        return -1;
    }
    FriBidiParType base_dir = FRIBIDI_PAR_LTR;
    FriBidiLevel lvl = fribidi_log2vis(logical, n, &base_dir, visual, NULL, NULL, NULL);
    if (lvl == 0) {
        fprintf(stderr, "fribidi_log2vis failed\n");
        return -1;
    }
    if (memcmp(logical, visual, (size_t)n * sizeof(FriBidiChar)) == 0) {
        fprintf(stderr, "fribidi_log2vis did not reorder RTL characters\n");
        return -1;
    }
    printf("FRIBIDI: OK\n");
    return 0;
}

static int test_harfbuzz(void) {
    hb_blob_t* blob = hb_blob_create_from_file("/usr/share/fonts/cantarell/Cantarell-VF.otf");
    if (!blob || hb_blob_get_length(blob) == 0) {
        fprintf(stderr, "hb_blob_create_from_file failed\n");
        if (blob) hb_blob_destroy(blob);
        return -1;
    }
    hb_face_t* face = hb_face_create(blob, 0);
    hb_font_t* font = hb_font_create(face);
    hb_buffer_t* buf = hb_buffer_create();

    hb_buffer_add_utf8(buf, "Hello fi fl Silt", -1, 0, -1);
    hb_buffer_guess_segment_properties(buf);
    hb_shape(font, buf, NULL, 0);

    unsigned int glyph_count = 0;
    hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &glyph_count);
    hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &glyph_count);
    (void)info;
    long total_x_advance = 0;
    for (unsigned int i = 0; i < glyph_count; i++) {
        total_x_advance += pos[i].x_advance;
    }

    hb_buffer_destroy(buf);
    hb_font_destroy(font);
    hb_face_destroy(face);
    hb_blob_destroy(blob);

    if (glyph_count == 0 || total_x_advance <= 0) {
        fprintf(stderr, "harfbuzz shaping failed: count=%u advance=%ld\n", glyph_count, total_x_advance);
        return -1;
    }
    printf("HARFBUZZ: OK\n");
    return 0;
}

static int test_pango_cairo(void) {
    enum { W = 320, H = 128 };
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return -1;
    cairo_t* cr = cairo_create(surf);

    cairo_set_source_rgb(cr, 0.1, 0.12, 0.18);
    cairo_paint(cr);

    PangoLayout* layout = pango_cairo_create_layout(cr);
    if (!layout) return -1;
    PangoFontDescription* desc = pango_font_description_from_string("Cantarell 20");
    if (!desc) return -1;
    pango_layout_set_font_description(layout, desc);
    pango_font_description_free(desc);

    /* "<b>Silt</b> <i>GNOME</i> — مرحبا" */
    pango_layout_set_markup(
        layout,
        "<b>Silt</b> <i>GNOME</i> \xe2\x80\x94 \xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7",
        -1
    );

    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(layout, &pw, &ph);
    if (pw <= 0 || ph <= 0) {
        fprintf(stderr, "pango_layout_get_pixel_size invalid: %dx%d\n", pw, ph);
        g_object_unref(layout);
        cairo_destroy(cr);
        cairo_surface_destroy(surf);
        return -1;
    }

    cairo_set_source_rgb(cr, 0.95, 0.95, 0.98);
    cairo_move_to(cr, 16.0, 24.0);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    cairo_destroy(cr);

    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    unsigned int first_px = *(const unsigned int*)data;
    int diff_count = 0;
    for (int y = 0; y < H; y++) {
        const unsigned int* row = (const unsigned int*)(data + y * stride);
        for (int x = 0; x < W; x++) {
            if (row[x] != first_px) diff_count++;
        }
    }
    if (diff_count < 100) {
        fprintf(stderr, "pango cairo surface looks uniform (diff=%d)\n", diff_count);
        cairo_surface_destroy(surf);
        return -1;
    }

    cairo_status_t pst = cairo_surface_write_to_png(surf, "/tmp/m12b-pango.png");
    cairo_surface_destroy(surf);
    if (pst != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "cairo_surface_write_to_png failed: %s (errno=%d)\n",
                cairo_status_to_string(pst), errno);
        return -1;
    }

    FILE* fp = fopen("/tmp/m12b-pango.png", "rb");
    if (!fp) {
        fprintf(stderr, "fopen /tmp/m12b-pango.png failed: errno=%d\n", errno);
        return -1;
    }
    unsigned char magic[8] = {0};
    size_t nread = fread(magic, 1, sizeof(magic), fp);
    fclose(fp);
    const unsigned char expected_magic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (nread != 8 || memcmp(magic, expected_magic, 8) != 0) {
        fprintf(stderr, "invalid PNG magic bytes\n");
        return -1;
    }

    printf("PANGO_CAIRO: OK\n");
    return 0;
}

int main(void) {
    if (test_fribidi() != 0) return 1;
    if (test_harfbuzz() != 0) return 2;
    if (test_pango_cairo() != 0) return 3;
    printf("ALL_M12B_OK\n");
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
            [
                str(sdk_pc),
                "--cflags",
                "--libs",
                "pango",
                "pangocairo",
                "pangoft2",
                "harfbuzz",
                "fribidi",
                "cairo",
                "fontconfig",
                "freetype2",
                "gobject-2.0",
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

        smoke_src = td_path / "m12b_smoke.c"
        smoke_src.write_text(SMOKE_C, encoding="utf-8")
        smoke_root = td_path / "smoke-root"
        (smoke_root / "bin").mkdir(parents=True)
        subprocess.run(
            [str(sdk_cc), str(smoke_src), *pc_flags, "-o", str(smoke_root / "bin" / "m12b-smoke")],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m12b-smoke",
                "version": "1.0.0",
                "release": 1,
                "summary": "M12b FriBidi + HarfBuzz + Pango smoke test",
                "license": "MIT",
                "requires": ["pango", "harfbuzz", "fribidi", "cantarell-fonts"],
            },
            smoke_root,
            repo_dir / "m12b-smoke-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m12b.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=192)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m12b.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M12B_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M12B_UPD", timeout=60)
                out = run_cmd(q, "/bin/pkg install -y m12b-smoke", "M12B_INST", timeout=1200)
                assert "committed" in out, out

                out = run_cmd(q, "/bin/m12b-smoke", "M12B_SMOKE", timeout=180)
                for expected in (
                    "FRIBIDI: OK",
                    "HARFBUZZ: OK",
                    "PANGO_CAIRO: OK",
                    "ALL_M12B_OK",
                ):
                    assert expected in out, f"missing {expected} in:\n{out}"

                for pkg_name, tag in (
                    ("m12b-smoke", "M12B_VER1"),
                    ("pango", "M12B_VER2"),
                    ("harfbuzz", "M12B_VER3"),
                ):
                    out = run_cmd(q, f"/bin/pkg verify {pkg_name}", tag, timeout=60)
                    assert "OK" in out, out

                print("[m12b] All FriBidi, HarfBuzz & Pango checks PASSED")
            except Exception:
                log_p = td_path / "m12b.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m12b.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
