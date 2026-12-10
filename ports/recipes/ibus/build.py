#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import stat
import subprocess


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    host_pc = bld_dir / "host-pkg-config"
    host_pc.write_text(
        "#!/bin/sh\n"
        "exec env -u PKG_CONFIG_DIR -u PKG_CONFIG_LIBDIR "
        "-u PKG_CONFIG_SYSROOT_DIR -u PKG_CONFIG_PATH "
        "/usr/bin/pkg-config \"$@\"\n",
        encoding="utf-8",
    )
    host_pc.chmod(host_pc.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    env = os.environ.copy()
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_FOR_BUILD"] = str(host_pc)
    env["CC_FOR_BUILD"] = "/usr/bin/gcc"
    env["CFLAGS"] = "-O2"
    env["CFLAGS_FOR_BUILD"] = "-O2"
    env["CPPFLAGS_FOR_BUILD"] = ""
    env["LDFLAGS_FOR_BUILD"] = ""
    tool_overrides = [
        "GLIB_COMPILE_RESOURCES=/usr/bin/glib-compile-resources",
        "GLIB_GENMARSHAL=/usr/bin/glib-genmarshal",
        "GLIB_MKENUMS=/usr/bin/glib-mkenums",
        "GDBUS_CODEGEN=/usr/bin/gdbus-codegen",
    ]
    for item in tool_overrides:
        k, v = item.split("=", 1)
        env[k] = v

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            "--enable-shared",
            "--disable-static",
            "--disable-gtk2",
            "--disable-gtk3",
            "--disable-gtk4",
            "--disable-xim",
            "--disable-wayland",
            "--disable-appindicator",
            "--disable-python2",
            "--disable-python-library",
            "--disable-setup",
            "--disable-engine",
            "--disable-ui",
            "--disable-libnotify",
            "--disable-tests",
            "--disable-install-tests",
            "--disable-systemd-services",
            "--disable-dconf",
            "--enable-memconf",
            "--disable-introspection",
            "--disable-vala",
            "--disable-gtk-doc",
            "--disable-emoji-dict",
            "--disable-unicode-dict",
            "--disable-dbus-python-check",
            "ac_cv_c_bigendian=no",
            f"PKG_CONFIG_FOR_BUILD={host_pc}",
            *tool_overrides,
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}", "-C", "src", *tool_overrides], cwd=bld_dir, env=env, check=True)
    subprocess.run(["make", "-C", "src", "install", f"DESTDIR={stg_dir}", *tool_overrides], cwd=bld_dir, env=env, check=True)
    subprocess.run(["make", "install-pkgconfigDATA", f"DESTDIR={stg_dir}"], cwd=bld_dir, env=env, check=True)

    for la in stg_dir.rglob("*.la"):
        la.unlink()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
