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
    jobs = str(os.cpu_count() or 4)

    syscfg = src_dir / "src" / "syscfg"
    gnu_h = syscfg / "lock-obj-pub.aarch64-unknown-linux-gnu.h"
    musl_h = syscfg / "lock-obj-pub.aarch64-unknown-linux-musl.h"
    if gnu_h.is_file() and not musl_h.exists():
        shutil.copy2(gnu_h, musl_h)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["CC_FOR_BUILD"] = "/usr/bin/clang"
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
            "--disable-nls",
            "--disable-doc",
            "--disable-tests",
            "--disable-languages",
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
