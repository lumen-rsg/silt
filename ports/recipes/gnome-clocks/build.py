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

    oggenc_wrap = host_bin / "oggenc"
    oggenc_wrap.write_text(
        f"#!{sys.executable}\n"
        "import subprocess, sys\n"
        "args = sys.argv[1:]\n"
        "inp = None\n"
        "out = None\n"
        "i = 0\n"
        "while i < len(args):\n"
        "    if args[i] == '-o' and i + 1 < len(args):\n"
        "        out = args[i + 1]; i += 2\n"
        "    elif args[i] == '--serial' and i + 1 < len(args):\n"
        "        i += 2\n"
        "    elif args[i].startswith('-'):\n"
        "        i += 1\n"
        "    else:\n"
        "        inp = args[i]; i += 1\n"
        "subprocess.run(['/usr/bin/ffmpeg', '-loglevel', 'error', '-y', '-i', inp, '-c:a', 'libvorbis', '-f', 'ogg', out], check=True)\n",
        encoding="utf-8",
    )
    oggenc_wrap.chmod(0o755)

    env = os.environ.copy()
    env["DESTDIR"] = str(stg_dir)
    env["PATH"] = f"{host_bin}:{sdk / 'bin'}:/usr/bin:/bin:{env.get('PATH', '')}"
    env["VALAC"] = str(host_bin / "valac")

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
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Ddocs=false",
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
