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

    sys.path.insert(0, str(silt_source / "tools"))
    import silt_vala

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    host_bin = silt_vala.create_valac_wrapper(bld_dir, silt_source, silt_build)
    silt_vala.install_blueprint_compiler(host_bin, silt_source, silt_build)

    env = os.environ.copy()
    env["DESTDIR"] = str(stg_dir)
    env["PATH"] = f"{host_bin}:{sdk / 'bin'}:/usr/bin:/bin:{env.get('PATH', '')}"
    env["VALAC"] = str(host_bin / "valac")

    c_args = ",".join(
        [
            "'-DVALA_STRICT_C'",
            "'-Wno-incompatible-pointer-types'",
            "'-Wno-incompatible-function-pointer-types'",
            "'-Wno-incompatible-pointer-types-discards-qualifiers'",
            "'-Wno-unused-variable'",
            "'-Wno-unused-but-set-variable'",
        ]
    )

    subprocess.run(
        [
            "meson",
            "setup",
            str(bld_dir),
            str(src_dir),
            "--cross-file",
            str(sdk / "meson-cross.ini"),
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--libexecdir=/lib/gnome-calculator",
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Ddisable-introspection=true",
            "-Dgcalc=false",
            "-Dgci=false",
            "-Ddoc=false",
            f"-Dlibpath={sdk / 'lib'}",
            f"-Dc_args=[{c_args}]",
        ],
        cwd=src_dir,
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
