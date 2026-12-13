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

    config_in = (src_dir / "src" / "config.rs.in").read_text(encoding="utf-8")
    config_rs = (
        config_in.replace("@APP_ID@", '"org.gnome.Tour"')
        .replace("@PKGDATADIR@", '"/usr/share/gnome-tour"')
        .replace("@PROFILE@", '""')
        .replace("@VERSION@", '"50.0"')
        .replace("@GETTEXT_PACKAGE@", '"gnome-tour"')
        .replace("@LOCALEDIR@", '"/usr/share/locale"')
    )
    (src_dir / "src" / "config.rs").write_text(config_rs, encoding="utf-8")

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
    env["PATH"] = f"{sdk / 'bin'}:{cargo_bin}:{os.environ.get('PATH', '/usr/bin:/bin')}"
    env["CARGO_TARGET_DIR"] = str(cargo_target_dir)
    env["CARGO_PROFILE_RELEASE_LTO"] = "false"
    env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(rust_linker)
    env["RUSTFLAGS"] = (
        f"--cfg=rustix_use_libc -C target-feature=-crt-static -L native={sdk / 'lib'}"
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
        ],
        cwd=src_dir,
        env=env,
        check=True,
    )

    bin_src = cargo_target_dir / "aarch64-unknown-linux-musl" / "release" / "gnome-tour"
    bin_dir = stg_dir / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    bin_dst = bin_dir / "gnome-tour"
    shutil.copy2(bin_src, bin_dst)
    bin_dst.chmod(0o755)

    strip_tool = shutil.which("aarch64-none-elf-strip", path=env["PATH"]) or shutil.which("llvm-strip")
    if strip_tool:
        subprocess.run([strip_tool, "--strip-unneeded", str(bin_dst)], check=True)

    pkgdatadir = stg_dir / "usr" / "share" / "gnome-tour"
    pkgdatadir.mkdir(parents=True, exist_ok=True)
    glib_compile_resources = "/usr/bin/glib-compile-resources"
    subprocess.run(
        [
            glib_compile_resources,
            "--sourcedir",
            str(src_dir / "data"),
            "--sourcedir",
            str(src_dir / "data" / "resources"),
            "--target",
            str(pkgdatadir / "resources.gresource"),
            str(src_dir / "data" / "resources.gresource.xml"),
        ],
        check=True,
    )

    app_id = "org.gnome.Tour"
    data_dir = src_dir / "data"

    apps_dir = stg_dir / "usr" / "share" / "applications"
    apps_dir.mkdir(parents=True, exist_ok=True)
    desktop = (data_dir / "org.gnome.Tour.desktop.in.in").read_text(encoding="utf-8")
    desktop = desktop.replace("@icon@", app_id)
    (apps_dir / f"{app_id}.desktop").write_text(desktop, encoding="utf-8")

    dbus_dir = stg_dir / "usr" / "share" / "dbus-1" / "services"
    dbus_dir.mkdir(parents=True, exist_ok=True)
    service = (data_dir / "org.gnome.Tour.service.in").read_text(encoding="utf-8")
    service = service.replace("@app-id@", app_id).replace("@bindir@", "/bin")
    (dbus_dir / f"{app_id}.service").write_text(service, encoding="utf-8")

    scalable_dir = stg_dir / "usr" / "share" / "icons" / "hicolor" / "scalable" / "apps"
    scalable_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(data_dir / "icons" / f"{app_id}.svg", scalable_dir / f"{app_id}.svg")

    symbolic_dir = stg_dir / "usr" / "share" / "icons" / "hicolor" / "symbolic" / "apps"
    symbolic_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(data_dir / "icons" / f"{app_id}-symbolic.svg", symbolic_dir / f"{app_id}-symbolic.svg")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
