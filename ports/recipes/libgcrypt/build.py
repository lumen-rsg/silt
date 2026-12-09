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
    env["CC_FOR_BUILD"] = "/usr/bin/clang"
    env["CFLAGS"] = "-O2"
    gpgrt = sdk / "bin" / "gpgrt-config"
    if gpgrt.is_file():
        env["GPGRT_CONFIG"] = str(gpgrt)
    gpg_err_cfg = sdk / "bin" / "gpg-error-config"
    if gpg_err_cfg.is_file():
        env["GPG_ERROR_CONFIG"] = str(gpg_err_cfg)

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
            "--disable-asm",
            "--disable-doc",
            f"--with-libgpg-error-prefix={sdk / 'usr'}",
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
