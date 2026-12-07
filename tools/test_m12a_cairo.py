#!/usr/bin/env python3
"""Verify M12a: FreeType 2, Fontconfig, Cantarell fonts, and Cairo (2D + GObject + PNG) in SMP4 QEMU."""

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
#include <ft2build.h>
#include FT_FREETYPE_H
#include <fontconfig/fontconfig.h>
#include <cairo.h>
#include <cairo-gobject.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_freetype(void) {
    FT_Library lib = NULL;
    if (FT_Init_FreeType(&lib) != 0) return -1;
    FT_Face face = NULL;
    if (FT_New_Face(lib, "/usr/share/fonts/cantarell/Cantarell-VF.otf", 0, &face) != 0) {
        fprintf(stderr, "FT_New_Face failed\n");
        return -1;
    }
    if (FT_Set_Pixel_Sizes(face, 0, 24) != 0) return -1;
    if (FT_Load_Char(face, 'A', FT_LOAD_RENDER) != 0) return -1;
    FT_Bitmap* bm = &face->glyph->bitmap;
    if (bm->width == 0 || bm->rows == 0) return -1;
    unsigned long ink = 0;
    for (unsigned int y = 0; y < bm->rows; y++) {
        for (unsigned int x = 0; x < bm->width; x++) {
            ink += bm->buffer[y * (unsigned int)abs(bm->pitch) + x];
        }
    }
    FT_Done_Face(face);
    FT_Done_FreeType(lib);
    if (ink == 0) return -1;
    printf("FREETYPE: OK\n");
    return 0;
}

static int test_fontconfig(void) {
    FcConfig* cfg = FcInitLoadConfigAndFonts();
    if (!cfg) return -1;
    FcPattern* pat = FcNameParse((const FcChar8*)"Cantarell");
    if (!pat) return -1;
    FcConfigSubstitute(cfg, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern* match = FcFontMatch(cfg, pat, &res);
    FcPatternDestroy(pat);
    if (!match || res != FcResultMatch) {
        fprintf(stderr, "FcFontMatch failed: %d\n", (int)res);
        return -1;
    }
    FcChar8* file = NULL;
    int ok = (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch &&
              file && strstr((const char*)file, ".otf") != NULL);
    if (!ok) {
        fprintf(stderr, "FcPatternGetString FC_FILE failed: %s\n", file ? (const char*)file : "null");
    }
    FcPatternDestroy(match);
    FcConfigDestroy(cfg);
    if (!ok) return -1;
    printf("FONTCONFIG: OK\n");
    return 0;
}

static int test_cairo_vector_text(void) {
    enum { W = 256, H = 128 };
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return -1;
    cairo_t* cr = cairo_create(surf);

    /* Dark background */
    cairo_set_source_rgb(cr, 0.1, 0.12, 0.18);
    cairo_paint(cr);

    /* Colored rectangle + anti-aliased circle */
    cairo_set_source_rgb(cr, 0.2, 0.6, 0.9);
    cairo_rectangle(cr, 16, 16, 64, 40);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 0.95, 0.5, 0.2);
    cairo_arc(cr, 200, 40, 22, 0, 6.2831853);
    cairo_fill(cr);

    /* Render text with Cantarell */
    cairo_select_font_face(cr, "Cantarell", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 28.0);
    cairo_text_extents_t ext = {0};
    cairo_text_extents(cr, "Silt GNOME", &ext);
    if (ext.width <= 20.0 || ext.height <= 10.0) {
        fprintf(stderr, "unexpected text extents: %f x %f\n", ext.width, ext.height);
        return -1;
    }
    cairo_set_source_rgb(cr, 0.95, 0.95, 0.98);
    cairo_move_to(cr, 20.0, 100.0);
    cairo_show_text(cr, "Silt GNOME");
    cairo_destroy(cr);

    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    unsigned long unique_sum = 0;
    unsigned int first_px = *(const unsigned int*)data;
    int diff_count = 0;
    for (int y = 0; y < H; y++) {
        const unsigned int* row = (const unsigned int*)(data + y * stride);
        for (int x = 0; x < W; x++) {
            unique_sum += row[x];
            if (row[x] != first_px) diff_count++;
        }
    }
    if (diff_count < 500 || unique_sum == 0) {
        fprintf(stderr, "cairo surface looks blank (diff=%d)\n", diff_count);
        return -1;
    }

    cairo_status_t pst = cairo_surface_write_to_png(surf, "/tmp/m12a-out.png");
    if (pst != CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "cairo_surface_write_to_png failed: %s (errno=%d)\n",
                cairo_status_to_string(pst), errno);
        return -1;
    }

    cairo_surface_t* read_surf = cairo_image_surface_create_from_png("/tmp/m12a-out.png");
    if (cairo_surface_status(read_surf) != CAIRO_STATUS_SUCCESS ||
        cairo_image_surface_get_width(read_surf) != W ||
        cairo_image_surface_get_height(read_surf) != H) {
        fprintf(stderr, "cairo_image_surface_create_from_png failed\n");
        return -1;
    }
    const unsigned char* rdata = cairo_image_surface_get_data(read_surf);
    int rstride = cairo_image_surface_get_stride(read_surf);
    for (int y = 0; y < H; y++) {
        if (memcmp(data + y * stride, rdata + y * rstride, (size_t)W * 4U) != 0) {
            fprintf(stderr, "PNG roundtrip pixel mismatch at row %d\n", y);
            return -1;
        }
    }
    cairo_surface_destroy(read_surf);
    cairo_surface_destroy(surf);
    printf("CAIRO_VECTOR_TEXT: OK\n");
    return 0;
}

static int test_cairo_gobject(void) {
    GType t_ctx = CAIRO_GOBJECT_TYPE_CONTEXT;
    GType t_surf = CAIRO_GOBJECT_TYPE_SURFACE;
    if (t_ctx == G_TYPE_INVALID || t_surf == G_TYPE_INVALID) return -1;
    printf("CAIRO_GOBJECT: OK\n");
    return 0;
}

int main(void) {
    if (test_freetype() != 0) return 1;
    if (test_fontconfig() != 0) return 2;
    if (test_cairo_vector_text() != 0) return 3;
    if (test_cairo_gobject() != 0) return 4;
    printf("ALL_M12A_OK\n");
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
            [str(sdk_pc), "--cflags", "--libs", "freetype2", "fontconfig", "cairo", "cairo-gobject", "libpng16"],
            text=True,
        )
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        smoke_src = td_path / "m12a_smoke.c"
        smoke_src.write_text(SMOKE_C, encoding="utf-8")
        smoke_root = td_path / "smoke-root"
        (smoke_root / "bin").mkdir(parents=True)
        subprocess.run(
            [str(sdk_cc), str(smoke_src), *pc_flags, "-o", str(smoke_root / "bin" / "m12a-smoke")],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m12a-smoke",
                "version": "1.0.0",
                "release": 1,
                "summary": "M12a FreeType + Fontconfig + Cantarell + Cairo smoke test",
                "license": "MIT",
                "requires": ["freetype", "fontconfig", "cantarell-fonts", "cairo"],
            },
            smoke_root,
            repo_dir / "m12a-smoke-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m12a.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=128)
            q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                                pick_free_port(), td_path / "m12a.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M12A_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M12A_UPD", timeout=60)
                out = run_cmd(q, "/bin/pkg install -y m12a-smoke", "M12A_INST", timeout=720)
                assert "committed" in out, out

                out = run_cmd(q, "/bin/m12a-smoke", "M12A_SMOKE", timeout=180)
                for expected in (
                    "FREETYPE: OK",
                    "FONTCONFIG: OK",
                    "CAIRO_VECTOR_TEXT: OK",
                    "CAIRO_GOBJECT: OK",
                    "ALL_M12A_OK",
                ):
                    assert expected in out, f"missing {expected} in:\n{out}"

                out = run_cmd(q, "/bin/pkg verify m12a-smoke", "M12A_VER1", timeout=60)
                assert "OK" in out, out
                out = run_cmd(q, "/bin/pkg verify cairo", "M12A_VER2", timeout=60)
                assert "OK" in out, out

                print("[m12a] All FreeType, Fontconfig, Cantarell & Cairo checks PASSED")
            except Exception:
                log_p = td_path / "m12a.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m12a.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
