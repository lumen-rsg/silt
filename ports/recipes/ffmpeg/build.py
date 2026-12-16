#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import subprocess


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["HOSTCC"] = "/usr/bin/clang"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--enable-cross-compile",
            "--arch=aarch64",
            "--cpu=cortex-a72",
            "--target-os=linux",
            f"--cc={sdk / 'bin' / 'silt-cc'}",
            f"--cxx={sdk / 'bin' / 'silt-c++'}",
            f"--ar={sdk / 'bin' / 'silt-ar'}",
            f"--ranlib={sdk / 'bin' / 'silt-ranlib'}",
            f"--nm={sdk / 'bin' / 'silt-nm'}",
            f"--strip={sdk / 'bin' / 'silt-strip'}",
            f"--pkg-config={sdk / 'bin' / 'silt-pkg-config'}",
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--enable-shared",
            "--disable-static",
            "--disable-doc",
            "--disable-debug",
            "--disable-stripping",
            "--enable-ffmpeg",
            "--enable-ffprobe",
            "--disable-ffplay",
            "--enable-neon",
            "--enable-pic",
            "--enable-zlib",
            "--enable-libdrm",
            "--enable-vaapi",
            "--enable-libdav1d",
            "--disable-vulkan",
            "--disable-xlib",
            "--disable-libxcb",
            "--disable-sdl2",
            "--disable-sndio",
            "--disable-alsa",
            "--disable-v4l2-m2m",
            "--disable-lzma",
            "--disable-bzlib",
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}"], cwd=bld_dir, env=env, check=True)
    subprocess.run(["make", "install", f"DESTDIR={stg_dir}"], cwd=bld_dir, env=env, check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
