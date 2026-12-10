#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"]) / "source"
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    host_bld = bld_dir / "host"
    target_bld = bld_dir / "target"
    host_bld.mkdir(parents=True, exist_ok=True)
    target_bld.mkdir(parents=True, exist_ok=True)

    # Stage 1: build host ICU tools cleanly with host clang/clang++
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
            str(src_dir / "configure"),
            "--disable-samples",
            "--disable-tests",
            "--disable-extras",
            "--disable-layoutex",
        ],
        cwd=host_bld,
        env=host_env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}"], cwd=host_bld, env=host_env, check=True)

    # Remove any prior ICU major version in SDK so -L$SDK/lib cannot shadow in-tree libs
    for old in (sdk / "lib").glob("libicu*.so*"):
        old.unlink()
    for old_pc in (sdk / "lib" / "pkgconfig").glob("icu-*.pc"):
        old_pc.unlink()
    old_inc = sdk / "usr" / "include" / "unicode"
    if old_inc.is_dir():
        shutil.rmtree(old_inc)

    # Stage 2: cross-compile target ICU for Silt AArch64
    target_env = os.environ.copy()
    target_env["CC"] = str(sdk / "bin" / "silt-cc")
    target_env["CXX"] = str(sdk / "bin" / "silt-c++")
    target_env["AR"] = str(sdk / "bin" / "silt-ar")
    target_env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    target_env["CFLAGS"] = "-O2 -DU_DISABLE_RENAMING=0"
    target_env["CXXFLAGS"] = "-O2 -std=c++17 -fno-exceptions"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            f"--with-cross-build={host_bld}",
            "--disable-samples",
            "--disable-tests",
            "--disable-extras",
            "--disable-layoutex",
            "--disable-static",
            "--enable-shared",
            "--with-data-packaging=library",
        ],
        cwd=target_bld,
        env=target_env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}"], cwd=target_bld, env=target_env, check=True)
    subprocess.run(
        ["make", f"DESTDIR={stg_dir}", "install"],
        cwd=target_bld,
        env=target_env,
        check=True,
    )

    for d in ("sbin", "usr/share/man", "usr/share/icu"):
        p = stg_dir / d
        if p.exists():
            shutil.rmtree(p)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
