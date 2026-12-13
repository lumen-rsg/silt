#!/usr/bin/env python3
"""Custom Silt port build script for gnome-maps with vendored host blueprint-compiler."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    repo_root = Path("/home/cv2/CLionProjects/silt-os")

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    tools_dir = bld_dir / "host-tools"
    tools_dir.mkdir(parents=True, exist_ok=True)
    bc_tar = repo_root / "subprojects" / "packagecache" / "blueprint-compiler-v0.22.2.tar.gz"
    assert bc_tar.is_file(), f"Missing {bc_tar}"
    with tarfile.open(bc_tar) as tf:
        tf.extractall(tools_dir)

    bc_script = tools_dir / "blueprint-compiler-v0.22.2" / "blueprint-compiler.py"
    if not bc_script.is_file():
        bc_script = tools_dir / "blueprint-compiler" / "blueprint-compiler.py"
    assert bc_script.is_file(), f"Missing blueprint-compiler.py under {tools_dir}"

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

    json_fmt = host_bin / "json-glib-format"
    json_fmt.write_text(
        f"#!{sys.executable}\n"
        "import json, sys\n"
        "args = sys.argv[1:]\n"
        "out = None\n"
        "inputs = []\n"
        "i = 0\n"
        "while i < len(args):\n"
        "    if args[i] == '--output' and i + 1 < len(args):\n"
        "        out = args[i + 1]; i += 2\n"
        "    elif args[i].startswith('--output='):\n"
        "        out = args[i].split('=', 1)[1]; i += 1\n"
        "    elif args[i].startswith('-'):\n"
        "        i += 1\n"
        "    else:\n"
        "        inputs.append(args[i]); i += 1\n"
        "data = json.load(open(inputs[0], 'r', encoding='utf-8'))\n"
        "text = json.dumps(data, separators=(',', ':'), ensure_ascii=False)\n"
        "if out:\n"
        "    open(out, 'w', encoding='utf-8').write(text)\n"
        "else:\n"
        "    sys.stdout.write(text)\n",
        encoding="utf-8",
    )
    json_fmt.chmod(0o755)

    env = os.environ.copy()
    env["DESTDIR"] = str(stg_dir)
    env["JSON_GLIB_FORMAT"] = str(json_fmt)
    env["XMLLINT"] = "/usr/bin/xmllint"
    env["PATH"] = f"{host_bin}:/usr/bin:/bin:{env.get('PATH', '')}"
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
        ],
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)

    # Silt rules: /bin/gnome-maps must be a real file (not an absolute symlink that resolves on host),
    # /usr/share lacks execute rights, and GJS imports.package derives app-id from the script basename
    # (org.gnome.Maps), so wrap /bin/gjs /usr/share/gnome-maps/org.gnome.Maps.
    bin_maps = stg_dir / "bin" / "gnome-maps"
    bin_maps.parent.mkdir(parents=True, exist_ok=True)
    if bin_maps.exists() or bin_maps.is_symlink():
        bin_maps.unlink()
    bin_maps.write_text(
        "#!/bin/sh\n"
        'exec /bin/gjs /usr/share/gnome-maps/org.gnome.Maps "$@"\n',
        encoding="utf-8",
    )
    bin_maps.chmod(0o755)

    service_file = stg_dir / "usr" / "share" / "dbus-1" / "services" / "org.gnome.Maps.service"
    service_file.write_text(
        "[D-BUS Service]\n"
        "Name=org.gnome.Maps\n"
        "Exec=/bin/gnome-maps --gapplication-service\n",
        encoding="utf-8",
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
