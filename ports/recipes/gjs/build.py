#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import urllib.request

GJS_RPM_URL = "https://kojipkgs.fedoraproject.org/packages/gjs/1.90.2/1.fc45/aarch64/gjs-1.90.2-1.fc45.aarch64.rpm"


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    silt_build = Path(os.environ["SILT_BUILD"])

    env = os.environ.copy()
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
            "-Dprofiler=disabled",
            "-Dinstalled_tests=false",
            "-Dbsymbolic_functions=false",
            "-Dreadline=disabled",
            "-Dskip_dbus_tests=true",
            "-Dskip_gtk_tests=true",
        ],
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)

    gjs_bin = stg_dir / "bin" / "gjs"
    if not gjs_bin.exists() and not gjs_bin.is_symlink():
        gjs_bin.symlink_to("gjs-console")

    # Install GjsPrivate-1.0.typelib for /lib/gjs/girepository-1.0/ from F45 RPM
    rpm_cache = silt_build / "ports-src" / "gir-rpms"
    rpm_cache.mkdir(parents=True, exist_ok=True)
    rpm_path = rpm_cache / GJS_RPM_URL.rsplit("/", 1)[-1]
    if not rpm_path.is_file():
        part = rpm_path.with_suffix(".part")
        print(f"[gjs] Downloading {rpm_path.name}...")
        urllib.request.urlretrieve(GJS_RPM_URL, part)
        part.replace(rpm_path)

    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        subprocess.run(
            f"rpm2cpio {rpm_path} | cpio -idmu --quiet ./usr/lib64/gjs/girepository-1.0/GjsPrivate-1.0.typelib",
            shell=True,
            cwd=td_p,
            check=True,
        )
        host_tl = td_p / "usr" / "lib64" / "gjs" / "girepository-1.0" / "GjsPrivate-1.0.typelib"
        if not host_tl.is_file():
            raise FileNotFoundError(f"missing extracted {host_tl}")
        host_gen = silt_build / "ports-build" / "gobject-introspection" / "build" / "host" / "tools" / "g-ir-generate"
        if host_gen.is_file():
            host_env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}
            xml = subprocess.check_output(
                [str(host_gen), f"--includedir={sdk / 'usr' / 'share' / 'gir-1.0'}", str(host_tl)],
                env=host_env,
                text=True,
            )
            assert 'shared-library="libgjs.so.0"' in xml, "GjsPrivate shared-library mismatch"

        dst_tl_dir = stg_dir / "lib" / "gjs" / "girepository-1.0"
        dst_tl_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(host_tl, dst_tl_dir / "GjsPrivate-1.0.typelib")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
