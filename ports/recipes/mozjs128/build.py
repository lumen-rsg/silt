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

    obj_dir = bld_dir / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    cargo_bin = Path.home() / ".cargo" / "bin"
    local_bin = Path.home() / ".local" / "bin"
    env["PATH"] = f"{sdk / 'bin'}:{cargo_bin}:{local_bin}:/usr/bin:/bin"
    env["PYTHON3"] = "/usr/bin/python3.12"
    env["SHELL"] = "/bin/sh"
    env["MOZ_MAKE_FLAGS"] = f"-j{jobs}"

    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["CXX"] = str(sdk / "bin" / "silt-c++")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["HOST_CC"] = "/usr/bin/clang"
    env["HOST_CXX"] = "/usr/bin/clang++"
    env["HOST_CFLAGS"] = "-O2"
    env["HOST_CXXFLAGS"] = "-O2"
    env["CFLAGS"] = "-O2 -fno-exceptions"
    env["CXXFLAGS"] = "-O2 -fno-exceptions"
    env["LDFLAGS"] = f"-L{sdk / 'lib'} -licuuc -licudata"
    env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(sdk / "bin" / "silt-cc")
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
    env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    # Prevent rust/cc crate from picking up host/target conflicts
    env["CC_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-cc")
    env["CXX_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-c++")
    env["AR_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-ar")

    subprocess.run(
        [
            "/usr/bin/python3.12",
            str(src_dir / "configure.py"),
            "--enable-project=js",
            "--target=aarch64-unknown-linux-musl",
            "--host=x86_64-unknown-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--disable-jit",
            "--disable-jemalloc",
            "--disable-tests",
            "--disable-debug",
            "--disable-debug-symbols",
            "--enable-optimize",
            "--enable-release",
            "--enable-shared-js",
            "--with-intl-api",
            "--with-system-icu",
            "--with-system-zlib",
            "--without-sysroot",
        ],
        cwd=obj_dir,
        env=env,
        check=True,
    )

    subprocess.run(["make", f"-j{jobs}"], cwd=obj_dir, env=env, check=True)
    subprocess.run(["make", f"DESTDIR={stg_dir}", "install"], cwd=obj_dir, env=env, check=True)

    # Remove huge static archive and static-linked shell binary from staging/runtime
    for rel in (
        "lib/libjs_static.ajs",
        "usr/lib/libjs_static.ajs",
        "bin/js128",
        "usr/bin/js128",
        "bin/js128-config",
        "usr/bin/js128-config",
    ):
        p = stg_dir / rel
        if p.exists():
            p.unlink()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
