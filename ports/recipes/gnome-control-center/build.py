#!/usr/bin/env python3
"""Custom Silt port build script for gnome-control-center with vendored host blueprint-compiler."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess


def main() -> None:
    sdk = Path(os.environ["SILT_SDK"])
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])

    bc_root = src_dir / "tools" / "blueprint-compiler" / "blueprint-compiler-v0.22.2"
    if not (bc_root / "blueprint-compiler.py").exists():
        bc_root = src_dir / "tools" / "blueprint-compiler"
    bc_script = bc_root / "blueprint-compiler.py"
    assert bc_script.exists(), f"Missing blueprint-compiler.py under {src_dir / 'tools'}"

    host_bin = bld_dir / "host-bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    bc_wrapper = host_bin / "blueprint-compiler"
    bc_wrapper.write_text(
        "#!/bin/sh\n"
        'if [ "$1" = "--version" ]; then echo "0.22.2"; exit 0; fi\n'
        f'export GI_TYPELIB_PATH="{sdk / "lib" / "girepository-1.0"}"\n'
        f'exec /usr/bin/python3 "{bc_script}" "$@"\n',
        encoding="utf-8",
    )
    bc_wrapper.chmod(0o755)

    env = os.environ.copy()
    env["PATH"] = f"{host_bin}:{env.get('PATH', '')}"
    xdg_data = env.get("XDG_DATA_DIRS", "/usr/share")
    env["XDG_DATA_DIRS"] = f"{sdk / 'usr' / 'share'}:{xdg_data}"

    subprocess.run(
        [
            "meson",
            "setup",
            str(bld_dir),
            str(src_dir),
            "--cross-file", str(sdk / "meson-cross.ini"),
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Ddocumentation=false",
            "-Dtests=false",
            "-Dsnap=false",
            "-Dmalcontent=false",
            "-Dibus=false",
            "-Dlocation-services=disabled",
            "-Dssh_socket_activation=false",
        ],
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)


if __name__ == "__main__":
    main()
