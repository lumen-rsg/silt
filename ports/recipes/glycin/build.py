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

    cargo_target_dir = bld_dir / "cargo-target"
    cargo_target_dir.mkdir(parents=True, exist_ok=True)

    rust_linker = bld_dir / "rust-linker"
    rust_linker.write_text(
        f"""#!/usr/bin/env python3
import os, sys
silt_cc = {str(sdk / "bin" / "silt-cc")!r}
args = [a for a in sys.argv[1:] if a != "-lgcc_s"]
os.execv(silt_cc, [silt_cc] + args)
""",
        encoding="utf-8",
    )
    rust_linker.chmod(0o755)

    env = os.environ.copy()
    cargo_bin = Path.home() / ".cargo" / "bin"
    env["PATH"] = f"{sdk / 'bin'}:{cargo_bin}:/usr/bin:/bin"
    env["CARGO_TARGET_DIR"] = str(cargo_target_dir)
    env["CARGO_PROFILE_RELEASE_LTO"] = "false"
    env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(rust_linker)
    env["RUSTFLAGS"] = (
        f"--cfg=rustix_use_libc -C target-feature=-crt-static -C link-arg=-Wl,-soname,libglycin-2.so.0 -L native={sdk / 'lib'}"
    )
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_ALLOW_CROSS"] = "1"
    env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
    env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    env["CC_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-cc")
    env["AR_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-ar")

    subprocess.run(
        [
            "cargo",
            "build",
            "--release",
            "--target",
            "aarch64-unknown-linux-musl",
            "-p",
            "libglycin",
        ],
        cwd=src_dir,
        env=env,
        check=True,
    )

    so_src = cargo_target_dir / "aarch64-unknown-linux-musl" / "release" / "libglycin.so"
    lib_dir = stg_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(so_src, lib_dir / "libglycin-2.so.0")
    (lib_dir / "libglycin-2.so").symlink_to("libglycin-2.so.0")

    inc_dst = stg_dir / "usr" / "include" / "glycin-2"
    inc_dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src_dir / "libglycin" / "include" / "glycin.h", inc_dst / "glycin.h")

    pc_dir = lib_dir / "pkgconfig"
    pc_dir.mkdir(parents=True, exist_ok=True)
    (pc_dir / "glycin-2.pc").write_text(
        """prefix=/usr
exec_prefix=${prefix}
libdir=/lib
includedir=${prefix}/include

Name: glycin-2
Description: Glycin: Extendable image decoding
Version: 2.2.6
Requires: gio-2.0 >= 2.60
Libs: -L${libdir} -lglycin-2
Cflags: -I${includedir}/glycin-2
""",
        encoding="utf-8",
    )

    env_gtk4 = env.copy()
    env_gtk4["RUSTFLAGS"] = (
        f"--cfg=rustix_use_libc -C target-feature=-crt-static -C link-arg=-Wl,-soname,libglycin-gtk4-2.so.0 "
        f"-L native={lib_dir} -L native={sdk / 'lib'}"
    )
    subprocess.run(
        [
            "cargo",
            "build",
            "--release",
            "--target",
            "aarch64-unknown-linux-musl",
            "-p",
            "libglycin-gtk4",
        ],
        cwd=src_dir,
        env=env_gtk4,
        check=True,
    )

    gtk4_so_src = cargo_target_dir / "aarch64-unknown-linux-musl" / "release" / "libglycin_gtk4.so"
    shutil.copy2(gtk4_so_src, lib_dir / "libglycin-gtk4-2.so.0")
    (lib_dir / "libglycin-gtk4-2.so").symlink_to("libglycin-gtk4-2.so.0")

    inc_gtk4 = stg_dir / "usr" / "include" / "glycin-gtk4-2"
    inc_gtk4.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src_dir / "libglycin" / "include" / "glycin-gtk4.h", inc_gtk4 / "glycin-gtk4.h")

    (pc_dir / "glycin-gtk4-2.pc").write_text(
        """prefix=/usr
exec_prefix=${prefix}
libdir=/lib
includedir=${prefix}/include

Name: glycin-gtk4-2
Description: Glycin: Extendable image decoding (GTK4 integration)
Version: 2.2.6
Requires: glycin-2 >= 2.2.6, gtk4
Libs: -L${libdir} -lglycin-gtk4-2
Cflags: -I${includedir}/glycin-gtk4-2
""",
        encoding="utf-8",
    )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
