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
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["CFLAGS"] = "-O2 -std=gnu17"
    env["CPPFLAGS"] = f"-I{sdk / 'usr' / 'include'}"
    env["LDFLAGS"] = f"-L{sdk / 'lib'}"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--bindir=/bin",
            "--libdir=/lib",
            "--datadir=/usr/share",
            "--mandir=/usr/share/man",
            "--without-guile",
            "--disable-nls",
            "--disable-posix-spawn",
            "ac_cv_func_getpgrp_void=yes",
            "ac_cv_func_setpgrp_void=yes",
            "ac_cv_func_posix_spawn=no",
            "ac_cv_func_posix_spawnattr_init=no",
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
