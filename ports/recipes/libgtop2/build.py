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

    compat_inc = bld_dir / "compat-inc"
    linux_inc = compat_inc / "linux"
    linux_inc.mkdir(parents=True, exist_ok=True)
    (linux_inc / "kdev_t.h").write_text(
        "#pragma once\n"
        "#define MAJOR(dev) (((dev) >> 8) & 0xff)\n"
        "#define MINOR(dev) ((dev) & 0xff)\n"
        "#define MKDEV(ma, mi) (((ma) << 8) | (mi))\n",
        encoding="utf-8",
    )

    # Fix configure's multi-line os_version_code bug on Fedora Rawhide / cross builds
    cfg_path = src_dir / "configure"
    cfg_text = cfg_path.read_text(encoding="utf-8")
    old_snip = 'os_version_code=`echo "$os_version_expr" | dc`'
    if old_snip in cfg_text:
        cfg_text = cfg_text.replace(old_snip, "os_version_code=396288")
        cfg_path.write_text(cfg_text, encoding="utf-8")

    env = os.environ.copy()
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["CC_FOR_BUILD"] = "/usr/bin/gcc"
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["CFLAGS"] = "-O2 -std=gnu17 -Wno-implicit-function-declaration -Wno-int-conversion"
    env["CPPFLAGS"] = f"-I{compat_inc} -I{sdk / 'usr' / 'include'}"
    env["LDFLAGS"] = f"-L{sdk / 'lib'}"

    subprocess.run(
        [
            str(cfg_path),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--libexecdir=/usr/libexec",
            "--datadir=/usr/share",
            "--enable-shared",
            "--disable-static",
            "--enable-introspection=no",
            "--disable-gtk-doc",
            "--without-x",
            "--without-examples",
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}"], cwd=bld_dir, env=env, check=True)
    subprocess.run(
        ["make", f"DESTDIR={stg_dir}", "libgtop_postinstall=true", "install"],
        cwd=bld_dir,
        env=env,
        check=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
