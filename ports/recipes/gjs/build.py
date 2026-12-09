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
    silt_build = Path(os.environ["SILT_BUILD"])

    env = os.environ.copy()
    subprocess.run(
        [
            "meson",
            "setup",
            str(bld_dir),
            str(src_dir),
            "--cross-file", str(sdk / "meson-cross.ini"),
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Dprofiler=disabled",
            "-Dinstalled_tests=false",
            "-Dbsymbolic_functions=false",
            "-Dreadline=disabled",
            "-Dskip_dbus_tests=true",
            "-Dskip_gtk_tests=true",
        ],
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)

    gjs_bin = stg_dir / "bin" / "gjs"
    if not gjs_bin.exists() and not gjs_bin.is_symlink():
        gjs_bin.symlink_to("gjs-console")

    # Install GjsPrivate-1.0.typelib for /lib/gjs/girepository-1.0/
    host_tl = Path("/usr/lib64/gjs/girepository-1.0/GjsPrivate-1.0.typelib")
    host_gen = silt_build / "ports-build" / "gobject-introspection" / "build" / "host" / "tools" / "g-ir-generate"
    if not host_tl.is_file():
        raise FileNotFoundError(f"missing {host_tl}")
    if host_gen.is_file():
        host_env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}
        xml = subprocess.check_output(
            [str(host_gen), f"--includedir={sdk / 'usr' / 'share' / 'gir-1.0'}", str(host_tl)],
            env=host_env,
            text=True,
        )
        assert 'shared-library="libgjs.so.0"' in xml, "GjsPrivate shared-library mismatch"

    dst_tl_dir = stg_dir / "lib" / "gjs" / "girepository-1.0"
    dst_tl_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(host_tl, dst_tl_dir / "GjsPrivate-1.0.typelib")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
