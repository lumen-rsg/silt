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
    silt_build = Path(os.environ["SILT_BUILD"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    for aux_name in ("config.sub", "config.guess"):
        dst = src_dir / "build-aux" / aux_name
        candidates = [
            Path("/usr/lib/rpm/redhat") / aux_name,
            silt_build / "ports-build" / "ibus" / "src" / aux_name,
            silt_build / "ports-build" / "fontconfig" / "src" / aux_name,
        ]
        for cand in candidates:
            if cand.is_file():
                shutil.copy2(cand, dst)
                break

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_DIR"] = ""
    env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
    env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    env["CFLAGS"] = "-O2"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--enable-shared",
            "--disable-static",
            "--with-builtin=pulse",
            "--enable-pulse",
            "--enable-null",
            "--disable-alsa",
            "--disable-oss",
            "--disable-gstreamer",
            "--disable-gtk",
            "--disable-gtk3",
            "--disable-tdb",
            "--disable-udev",
            "--disable-lynx",
            "--disable-gtk-doc",
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}"], cwd=bld_dir, env=env, check=True)
    subprocess.run(["make", "install", f"DESTDIR={stg_dir}"], cwd=bld_dir, env=env, check=True)

    for la in stg_dir.rglob("*.la"):
        la.unlink()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
