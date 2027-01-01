#!/usr/bin/env python3
"""Verify M11a/M11b: Silt SDK cross-compile, .spkg repo install, tcpipd flow control, and pcre2/expat/libpng/libjpeg-turbo."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession
from test_m10c_pkg import build_spkg


SMOKE_C = r"""
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <expat.h>
#include <png.h>
#include <jpeglib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_pcre2(void) {
    int errcode = 0;
    PCRE2_SIZE erroff = 0;
    pcre2_code* re = pcre2_compile(
        (PCRE2_SPTR)"^gnome-([0-9]+)\\.([0-9]+)$", PCRE2_ZERO_TERMINATED,
        0, &errcode, &erroff, NULL);
    if (!re) return -1;
    pcre2_match_data* md = pcre2_match_data_create_from_pattern(re, NULL);
    int rc = pcre2_match(re, (PCRE2_SPTR)"gnome-51.1", 10, 0, 0, md, NULL);
    if (rc != 3) return -1;
    PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);
    if (ov[3] - ov[2] != 2 || memcmp(&"gnome-51.1"[ov[2]], "51", 2) != 0) return -1;
    if (ov[5] - ov[4] != 1 || memcmp(&"gnome-51.1"[ov[4]], "1", 1) != 0) return -1;
    pcre2_match_data_free(md);
    pcre2_code_free(re);
    printf("PCRE2: OK\n");
    return 0;
}

typedef struct {
    int saw_gnome;
    int saw_desktop;
    char ver[16];
    char text[32];
} XmlState;

static void XMLCALL on_start(void* ud, const XML_Char* name, const XML_Char** atts) {
    XmlState* st = (XmlState*)ud;
    if (strcmp(name, "gnome") == 0) {
        st->saw_gnome = 1;
        for (int i = 0; atts && atts[i]; i += 2) {
            if (strcmp(atts[i], "version") == 0) {
                snprintf(st->ver, sizeof(st->ver), "%s", atts[i + 1]);
            }
        }
    } else if (strcmp(name, "desktop") == 0) {
        st->saw_desktop = 1;
    }
}

static void XMLCALL on_text(void* ud, const XML_Char* s, int len) {
    XmlState* st = (XmlState*)ud;
    if (st->saw_desktop && len > 0 && strlen(st->text) + (size_t)len < sizeof(st->text)) {
        strncat(st->text, s, (size_t)len);
    }
}

static int test_expat(void) {
    const char* doc = "<gnome version=\"51\"><desktop>silt</desktop></gnome>";
    XmlState st = {0};
    XML_Parser p = XML_ParserCreate(NULL);
    if (!p) return -1;
    XML_SetUserData(p, &st);
    XML_SetElementHandler(p, on_start, NULL);
    XML_SetCharacterDataHandler(p, on_text);
    if (XML_Parse(p, doc, (int)strlen(doc), 1) == XML_STATUS_ERROR) return -1;
    XML_ParserFree(p);
    if (!st.saw_gnome || !st.saw_desktop || strcmp(st.ver, "51") != 0 || strcmp(st.text, "silt") != 0) {
        return -1;
    }
    printf("EXPAT: OK\n");
    return 0;
}

typedef struct {
    uint8_t* data;
    size_t size;
    size_t cap;
    size_t pos;
} MemBuf;

static void png_mem_write(png_structp png_ptr, png_bytep data, png_size_t length) {
    MemBuf* b = (MemBuf*)png_get_io_ptr(png_ptr);
    if (b->size + length > b->cap) {
        b->cap = (b->size + length) * 2 + 1024;
        b->data = realloc(b->data, b->cap);
    }
    memcpy(b->data + b->size, data, length);
    b->size += length;
}

static void png_mem_flush(png_structp png_ptr) { (void)png_ptr; }

static void png_mem_read(png_structp png_ptr, png_bytep out, png_size_t length) {
    MemBuf* b = (MemBuf*)png_get_io_ptr(png_ptr);
    if (b->pos + length > b->size) png_error(png_ptr, "EOF");
    memcpy(out, b->data + b->pos, length);
    b->pos += length;
}

static int test_libpng(void) {
    enum { W = 16, H = 16 };
    uint8_t pixels[H][W * 4];
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            pixels[y][x * 4 + 0] = (uint8_t)(x * 16);
            pixels[y][x * 4 + 1] = (uint8_t)(y * 16);
            pixels[y][x * 4 + 2] = 0x5A;
            pixels[y][x * 4 + 3] = 0xFF;
        }
    }

    MemBuf mb = {0};
    png_structp wp = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop wi = png_create_info_struct(wp);
    if (!wp || !wi || setjmp(png_jmpbuf(wp))) return -1;
    png_set_write_fn(wp, &mb, png_mem_write, png_mem_flush);
    png_set_IHDR(wp, wi, W, H, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(wp, wi);
    png_bytep rows[H];
    for (int y = 0; y < H; y++) rows[y] = pixels[y];
    png_write_image(wp, rows);
    png_write_end(wp, NULL);
    png_destroy_write_struct(&wp, &wi);

    png_structp rp = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop ri = png_create_info_struct(rp);
    if (!rp || !ri || setjmp(png_jmpbuf(rp))) return -1;
    png_set_read_fn(rp, &mb, png_mem_read);
    png_read_info(rp, ri);
    if (png_get_image_width(rp, ri) != W || png_get_image_height(rp, ri) != H) return -1;
    uint8_t out_px[H][W * 4];
    png_bytep out_rows[H];
    for (int y = 0; y < H; y++) out_rows[y] = out_px[y];
    png_read_image(rp, out_rows);
    png_destroy_read_struct(&rp, &ri, NULL);
    free(mb.data);

    if (memcmp(pixels, out_px, sizeof(pixels)) != 0) return -1;
    printf("LIBPNG: OK\n");
    return 0;
}

static int test_libjpeg(void) {
    enum { W = 16, H = 16 };
    uint8_t rgb[H * W * 3];
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            rgb[(y * W + x) * 3 + 0] = 200;
            rgb[(y * W + x) * 3 + 1] = 100;
            rgb[(y * W + x) * 3 + 2] = 50;
        }
    }

    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    unsigned char* jbuf = NULL;
    unsigned long jsz = 0;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &jbuf, &jsz);
    cinfo.image_width = W;
    cinfo.image_height = H;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 95, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = &rgb[cinfo.next_scanline * W * 3];
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    struct jpeg_decompress_struct dinfo;
    dinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&dinfo);
    jpeg_mem_src(&dinfo, jbuf, jsz);
    if (jpeg_read_header(&dinfo, TRUE) != JPEG_HEADER_OK) return -1;
    jpeg_start_decompress(&dinfo);
    if (dinfo.output_width != W || dinfo.output_height != H) return -1;
    uint8_t out_rgb[H * W * 3];
    while (dinfo.output_scanline < dinfo.output_height) {
        JSAMPROW row = &out_rgb[dinfo.output_scanline * W * 3];
        jpeg_read_scanlines(&dinfo, &row, 1);
    }
    jpeg_finish_decompress(&dinfo);
    jpeg_destroy_decompress(&dinfo);
    free(jbuf);

    if (abs((int)out_rgb[0] - 200) > 10 || abs((int)out_rgb[1] - 100) > 10 || abs((int)out_rgb[2] - 50) > 10) {
        return -1;
    }
    printf("LIBJPEG: OK\n");
    return 0;
}

int main(void) {
    if (test_pcre2() != 0) return 1;
    if (test_expat() != 0) return 2;
    if (test_libpng() != 0) return 3;
    if (test_libjpeg() != 0) return 4;
    printf("ALL_M11B_OK\n");
    return 0;
}
"""


def build_disk_image(silt_source: Path, neva_source: Path, silt_build: Path, out_img: Path, size_mib: int) -> None:
    manifest = json.loads((silt_source / "rootfs" / "manifest.json").read_text(encoding="utf-8"))
    cmd = [
        sys.executable,
        str(silt_source / "tools" / "build_rootfs.py"),
        "--formatter", str(neva_source / "tools" / "mknevfs.py"),
        "--manifest", str(silt_source / "rootfs" / "manifest.json"),
        "--staging", str(silt_source / "rootfs"),
        "--output", str(out_img),
        "--size-mib", str(size_mib),
    ]
    skip_dirs = {"sdk", "ports-build", "ports-work", "ports-stage", "ports-sysroot", "ports-repo", "ports-src"}

    def is_fresh(path: Path) -> bool:
        if not path.is_file():
            return False
        parts = path.relative_to(silt_build).parts
        return not any(part in skip_dirs or part.endswith("-frozen") for part in parts)

    def find_artifact(target: str, preferred_roots: tuple[Path, ...]) -> Path | None:
        for root in preferred_roots:
            if not root.is_dir():
                continue
            hits = sorted(m for m in root.rglob(target) if is_fresh(m))
            if hits:
                return hits[0]
        hits = sorted(m for m in silt_build.rglob(target) if is_fresh(m))
        return hits[0] if hits else None

    app_roots = (silt_build / "apps", silt_build / "ports", silt_build / "tests" / "apps")
    for app in manifest["applications"]:
        if app == "dash":
            p = silt_build / "ports" / "dash" / "dash.elf"
        elif app == "nsh":
            p = silt_build / "apps" / "nsh" / "shell.elf"
        elif app == "weston":
            p = silt_build / "ports" / "weston" / "weston.elf"
        elif app in ("ssh", "sshd", "ssh-keygen", "sshd-auth", "sshd-session"):
            p = silt_build / "ports" / "openssh" / f"{app}.elf"
        elif app == "coreutils":
            p = silt_build / "ports" / "coreutils" / "coreutils.elf"
        elif app == "fileutils":
            p = silt_build / "apps" / "fileutils" / "fileutils.elf"
        elif app.startswith("check-"):
            p = silt_build / "tests" / "apps" / f"{app}.elf"
        else:
            p = silt_build / "apps" / app / f"{app}.elf"
        if not p.is_file():
            found = find_artifact(f"{app}.elf", app_roots) or find_artifact(app, app_roots)
            assert found is not None, f"missing {app}.elf in {silt_build}"
            p = found
        cmd.extend(["--app", app, str(p)])

    lib_roots = (silt_build / "ldso", silt_build / "ports", silt_build / "tests" / "apps")
    for lib in manifest["libraries"]:
        found = find_artifact(lib, lib_roots)
        assert found is not None, f"missing {lib} in {silt_build}"
        cmd.extend(["--lib", lib, str(found)])

    subprocess.run(cmd, check=True)


def start_http_server(root: Path):
    handler = partial(SimpleHTTPRequestHandler, directory=str(root))
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, httpd.server_address[1]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    args = ap.parse_args()

    sdk_cc = args.silt_build / "sdk" / "bin" / "silt-cc"
    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        smoke_src = td_path / "m11b_smoke.c"
        smoke_src.write_text(SMOKE_C, encoding="utf-8")
        smoke_root = td_path / "smoke-root"
        (smoke_root / "bin").mkdir(parents=True)
        subprocess.run(
            [
                str(sdk_cc),
                str(smoke_src),
                "-lpcre2-8",
                "-lexpat",
                "-lpng16",
                "-ljpeg",
                "-o",
                str(smoke_root / "bin" / "m11b-smoke"),
            ],
            check=True,
        )
        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m11b-smoke",
                "version": "1.0.0",
                "release": 1,
                "summary": "M11b ports smoke test binary",
                "license": "MIT",
                "requires": ["pcre2", "expat", "libpng", "libjpeg-turbo"],
            },
            smoke_root,
            repo_dir / "m11b-smoke-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m11.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=128)
            q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                                pick_free_port(), td_path / "m11.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M11_REPO", timeout=20)
                run_cmd(q, "/bin/pkg update", "M11_UPD", timeout=60)
                out = run_cmd(q, "/bin/pkg install -y m11b-smoke", "M11_INST", timeout=180)
                assert "committed" in out, out

                out = run_cmd(q, "/bin/m11b-smoke", "M11_SMOKE", timeout=20)
                for expected in ("PCRE2: OK", "EXPAT: OK", "LIBPNG: OK", "LIBJPEG: OK", "ALL_M11B_OK"):
                    assert expected in out, f"missing {expected} in:\n{out}"

                out = run_cmd(q, "/bin/pkg verify", "M11_VER", timeout=20)
                assert "OK" in out, out

                print("[m11ab] All SDK, .spkg Ports Pipeline & M11b Leaf Library checks PASSED")
            except Exception:
                log_p = td_path / "m11.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m11.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
