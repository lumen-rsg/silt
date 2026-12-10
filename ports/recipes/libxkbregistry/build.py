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

    tmp_dest = bld_dir / "destdir"
    if tmp_dest.exists():
        shutil.rmtree(tmp_dest)
    tmp_dest.mkdir(parents=True, exist_ok=True)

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
            "-Denable-x11=false",
            "-Denable-wayland=false",
            "-Denable-docs=false",
            "-Denable-tools=false",
            "-Denable-xkbregistry=true",
            "-Dxkb-config-root=/usr/share/X11/xkb",
        ],
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    inst_env = env.copy()
    inst_env["DESTDIR"] = str(tmp_dest)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=inst_env, check=True)

    # Copy only libxkbregistry + xkbregistry.pc + xkbregistry.h so in-tree libxkbcommon stays authoritative
    dst_lib = stg_dir / "lib"
    dst_pc = dst_lib / "pkgconfig"
    dst_inc = stg_dir / "usr" / "include" / "xkbcommon"
    dst_lib.mkdir(parents=True, exist_ok=True)
    dst_pc.mkdir(parents=True, exist_ok=True)
    dst_inc.mkdir(parents=True, exist_ok=True)

    for so_file in (tmp_dest / "lib").glob("libxkbregistry.so*"):
        shutil.copy2(so_file, dst_lib / so_file.name, follow_symlinks=False)

    shutil.copy2(tmp_dest / "lib" / "pkgconfig" / "xkbregistry.pc", dst_pc / "xkbregistry.pc")
    shutil.copy2(tmp_dest / "usr" / "include" / "xkbcommon" / "xkbregistry.h", dst_inc / "xkbregistry.h")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
