#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])

    target_bld = bld_dir / "target"
    host_bld = bld_dir / "host"

    # 1. Cross-compile target libgirepository-1.0.so.1 + headers + .pc
    target_env = os.environ.copy()
    subprocess.run(
        [
            "meson",
            "setup",
            str(target_bld),
            str(src_dir),
            "--cross-file", str(sdk / "meson-cross.ini"),
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Dbuild_introspection_data=false",
            "-Dcairo=enabled",
            "-Ddoctool=disabled",
            "-Dtests=false",
            "-Dgtk_doc=false",
        ],
        env=target_env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(target_bld)], env=target_env, check=True)
    subprocess.run(["ninja", "-C", str(target_bld), "install"], env=target_env, check=True)

    # 2. Build native host g-ir-compiler and g-ir-generate
    host_env = {
        "PATH": "/usr/bin:/bin",
        "LC_ALL": "C",
        "CC": "/usr/bin/clang",
        "CXX": "/usr/bin/clang++",
    }
    if "HOME" in os.environ:
        host_env["HOME"] = os.environ["HOME"]

    subprocess.run(
        [
            "meson",
            "setup",
            str(host_bld),
            str(src_dir),
            "--prefix=/usr",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Dbuild_introspection_data=false",
            "-Dcairo=disabled",
            "-Ddoctool=disabled",
            "-Dtests=false",
            "-Dgtk_doc=false",
        ],
        env=host_env,
        check=True,
    )
    subprocess.run(
        ["ninja", "-C", str(host_bld), "tools/g-ir-compiler", "tools/g-ir-generate"],
        env=host_env,
        check=True,
    )
    for tool in ("g-ir-compiler", "g-ir-generate"):
        host_dst = sdk / "bin" / f"silt-{tool}"
        shutil.copy2(host_bld / "tools" / tool, host_dst)
        host_dst.chmod(0o755)

    # 3. Stage core .gir files in SDK and compile .typelib files for target runtime
    gir_dir = stg_dir / "usr" / "share" / "gir-1.0"
    tl_dir = stg_dir / "lib" / "girepository-1.0"
    gir_dir.mkdir(parents=True, exist_ok=True)
    tl_dir.mkdir(parents=True, exist_ok=True)

    host_girs = ("GLib-2.0.gir", "GLibUnix-2.0.gir", "GObject-2.0.gir", "GModule-2.0.gir", "Gio-2.0.gir", "GioUnix-2.0.gir", "GIRepository-3.0.gir")
    for gf in host_girs:
        src_gf = Path("/usr/share/gir-1.0") / gf
        if not src_gf.is_file():
            raise FileNotFoundError(f"missing host GIR: {src_gf}")
        shutil.copy2(src_gf, gir_dir / gf)

    cairo_tpl = (src_dir / "gir" / "cairo-1.0.gir.in").read_text(encoding="utf-8")
    (gir_dir / "cairo-1.0.gir").write_text(
        cairo_tpl.replace("@CAIRO_SHARED_LIBRARY@", "libcairo-gobject.so.2"),
        encoding="utf-8",
    )

    static_girs = ("DBus-1.0.gir", "GL-1.0.gir", "fontconfig-2.0.gir", "freetype2-2.0.gir", "libxml2-2.0.gir", "xfixes-4.0.gir", "xlib-2.0.gir")
    for gf in static_girs:
        shutil.copy2(src_dir / "gir" / gf, gir_dir / gf)

    compile_order = [
        "GLib-2.0.gir",
        "GLibUnix-2.0.gir",
        "GObject-2.0.gir",
        "GModule-2.0.gir",
        "Gio-2.0.gir",
        "GioUnix-2.0.gir",
        "GIRepository-3.0.gir",
        "cairo-1.0.gir",
        "DBus-1.0.gir",
        "GL-1.0.gir",
        "fontconfig-2.0.gir",
        "freetype2-2.0.gir",
        "libxml2-2.0.gir",
        "xfixes-4.0.gir",
        "xlib-2.0.gir",
    ]
    gir_compiler = str(sdk / "bin" / "silt-g-ir-compiler")
    gir_generate = str(sdk / "bin" / "silt-g-ir-generate")

    for gf in compile_order:
        stem = gf[:-4]
        subprocess.run(
            [
                gir_compiler,
                f"--includedir={gir_dir}",
                str(gir_dir / gf),
                "-o",
                str(tl_dir / f"{stem}.typelib"),
            ],
            env=host_env,
            check=True,
        )

    host_girepo_tl = Path("/usr/lib64/girepository-1.0/GIRepository-2.0.typelib")
    if host_girepo_tl.is_file():
        gir_xml = subprocess.check_output(
            [gir_generate, f"--includedir={gir_dir}", str(host_girepo_tl)],
            env=host_env,
            text=True,
        )
        assert "libgirepository-1.0.so.1" in gir_xml, "unexpected GIRepository-2.0 shared-library"
        shutil.copy2(host_girepo_tl, tl_dir / "GIRepository-2.0.typelib")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
