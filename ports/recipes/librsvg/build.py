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

    cargo_target_dir = bld_dir / "cargo-target"
    cargo_target_dir.mkdir(parents=True, exist_ok=True)

    rust_linker = bld_dir / "rust-linker"
    rust_linker.write_text(
        f"""#!/usr/bin/env python3
import os, sys
silt_cc = {str(sdk / "bin" / "silt-cc")!r}
args = [a for a in sys.argv[1:] if a != "-lgcc_s"]
os.execv(silt_cc, [silt_cc] + args)
""",
        encoding="utf-8",
    )
    rust_linker.chmod(0o755)

    env = os.environ.copy()
    cargo_bin = Path.home() / ".cargo" / "bin"
    env["PATH"] = f"{sdk / 'bin'}:{cargo_bin}:/usr/bin:/bin"
    env["CARGO_TARGET_DIR"] = str(cargo_target_dir)
    env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(rust_linker)
    env["RUSTFLAGS"] = (
        f"-C target-feature=-crt-static -C link-arg=-Wl,-soname,librsvg-2.so.2 -L native={sdk / 'lib'}"
    )
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_ALLOW_CROSS"] = "1"
    env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
    env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    env["CC_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-cc")
    env["AR_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-ar")

    subprocess.run(
        [
            "cargo",
            "build",
            "--release",
            "--target",
            "aarch64-unknown-linux-musl",
            "-p",
            "librsvg-c",
            "--features",
            "capi,pixbuf",
        ],
        cwd=src_dir,
        env=env,
        check=True,
    )

    so_src = cargo_target_dir / "aarch64-unknown-linux-musl" / "release" / "librsvg_2.so"
    lib_dir = stg_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    so_real = lib_dir / "librsvg-2.so.2.63.4"
    shutil.copy2(so_src, so_real)
    (lib_dir / "librsvg-2.so.2").symlink_to("librsvg-2.so.2.63.4")
    (lib_dir / "librsvg-2.so").symlink_to("librsvg-2.so.2")

    inc_src = src_dir / "include" / "librsvg"
    inc_dst = stg_dir / "usr" / "include" / "librsvg-2.0" / "librsvg"
    inc_dst.mkdir(parents=True, exist_ok=True)
    for h in ("rsvg.h", "rsvg-cairo.h", "rsvg-pixbuf.h"):
        shutil.copy2(inc_src / h, inc_dst / h)

    feat_txt = (inc_src / "rsvg-features.h.in").read_text(encoding="utf-8")
    feat_txt = feat_txt.replace("@LIBRSVG_HAVE_PIXBUF@", "1")
    (inc_dst / "rsvg-features.h").write_text(feat_txt, encoding="utf-8")

    ver_txt = (inc_src / "rsvg-version.h.in").read_text(encoding="utf-8")
    ver_txt = (
        ver_txt.replace("@LIBRSVG_MAJOR_VERSION@", "2")
        .replace("@LIBRSVG_MINOR_VERSION@", "63")
        .replace("@LIBRSVG_MICRO_VERSION@", "4")
        .replace("@PACKAGE_VERSION@", "2.63.4")
    )
    (inc_dst / "rsvg-version.h").write_text(ver_txt, encoding="utf-8")

    pc_dir = lib_dir / "pkgconfig"
    pc_dir.mkdir(parents=True, exist_ok=True)
    (pc_dir / "librsvg-2.0.pc").write_text(
        """prefix=/usr
exec_prefix=${prefix}
libdir=/lib
includedir=${prefix}/include

svgz_supported=true
css_supported=true

Name: librsvg
Description: library that renders svg files
Version: 2.63.4
Requires: glib-2.0 >= 2.50.0, gio-2.0 >= 2.50.0, cairo >= 1.18.0, gdk-pixbuf-2.0 >= 2.20
Requires.private: cairo-gobject >= 1.18.0, cairo-png >= 1.18.0, pangocairo >= 1.50.0, pangoft2 >= 1.50.0, freetype2, harfbuzz, libxml-2.0, gmodule-2.0
Libs: -L${libdir} -lrsvg-2 -lm
Cflags: -I${includedir}/librsvg-2.0
""",
        encoding="utf-8",
    )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
