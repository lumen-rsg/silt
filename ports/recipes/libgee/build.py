#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys


def main() -> int:
    silt_source = Path(os.environ["SILT_SOURCE"])
    silt_build = Path(os.environ["SILT_BUILD"])
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    sys.path.insert(0, str(silt_source / "tools"))
    import silt_vala

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    host_bin = silt_vala.create_valac_wrapper(bld_dir, silt_source, silt_build)

    env = os.environ.copy()
    env["PATH"] = f"{host_bin}:{silt_build / 'host-vala' / 'bin'}:{sdk / 'bin'}:/usr/bin:/bin:{env.get('PATH', '')}"
    env["VALAC"] = str(host_bin / "valac")
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["CFLAGS"] = (
        "-O2 -Wno-error -Wno-incompatible-pointer-types "
        "-Wno-incompatible-function-pointer-types"
    )
    env["CPPFLAGS"] = f"-I{sdk / 'usr' / 'include'}"
    env["LDFLAGS"] = f"-L{sdk / 'lib'}"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--disable-introspection",
            "--enable-vala",
            "--enable-shared",
            "--disable-static",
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
