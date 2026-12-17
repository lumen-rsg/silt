#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import subprocess


def _refresh_vendored_checksum(crate_dir: Path, rel_paths: list[str]) -> None:
    cs_path = crate_dir / ".cargo-checksum.json"
    if not cs_path.is_file():
        return
    data = json.loads(cs_path.read_text(encoding="utf-8"))
    files = data.get("files", {})
    changed = False
    for rel in rel_paths:
        target = crate_dir / rel
        if target.is_file():
            digest = hashlib.sha256(target.read_bytes()).hexdigest()
            if files.get(rel) != digest:
                files[rel] = digest
                changed = True
    if changed:
        cs_path.write_text(json.dumps(data, separators=(",", ":")), encoding="utf-8")


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)
    _refresh_vendored_checksum(
        src_dir / "third_party" / "rust" / "glslopt",
        ["glsl-optimizer/include/c11/threads_posix.h"],
    )
    _refresh_vendored_checksum(
        src_dir / "third_party" / "rust" / "bindgen",
        ["clang.rs"],
    )

    obj_dir = bld_dir / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    # Prevent SDK pylib (Mako 1.4+ for Mesa) from shadowing Firefox's vendored Mako 1.2.2.
    env.pop("PYTHONPATH", None)
    cargo_bin = Path.home() / ".cargo" / "bin"
    local_bin = Path.home() / ".local" / "bin"
    env["PATH"] = f"{sdk / 'bin'}:{cargo_bin}:{local_bin}:/usr/bin:/bin"
    env["PYTHON3"] = "/usr/bin/python3.12"
    env["SHELL"] = "/bin/sh"
    env["MOZ_MAKE_FLAGS"] = f"-j{jobs}"

    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["CXX"] = str(sdk / "bin" / "silt-c++")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["HOST_CC"] = "/usr/bin/clang"
    env["HOST_CXX"] = "/usr/bin/clang++"
    env["HOST_CFLAGS"] = "-O2"
    env["HOST_CXXFLAGS"] = "-O2"
    env["CFLAGS"] = "-O2"
    env["CXXFLAGS"] = "-O2"
    env["LDFLAGS"] = f"-L{sdk / 'lib'} -Wl,-rpath,/lib/firefox"

    env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(sdk / "bin" / "silt-cc")
    env["CC_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-cc")
    env["CXX_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-c++")
    env["AR_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-ar")
    env["RUSTFLAGS"] = "-C target-feature=-crt-static"
    env["BINDGEN_CFLAGS"] = (
        "--target=aarch64-linux-musl -march=armv8-a -nostdinc -nostdinc++ "
        f"-isystem {sdk}/usr/include/c++/v1 "
        f"-isystem {sdk}/usr/include "
        "-isystem /usr/lib/clang/23/include"
    )

    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
    env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)

    subprocess.run(
        [
            "/usr/bin/python3.12",
            str(src_dir / "configure.py"),
            "--enable-project=browser",
            "--target=aarch64-unknown-linux-musl",
            "--host=x86_64-unknown-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--enable-default-toolkit=cairo-gtk3-wayland-only",
            "--enable-release",
            "--enable-optimize",
            "--disable-debug",
            "--disable-debug-symbols",
            "--disable-tests",
            "--disable-crashreporter",
            "--disable-updater",
            "--disable-profiling",
            "--disable-jemalloc",
            "--disable-elf-hack",
            "--disable-sandbox",
            "--disable-parental-controls",
            "--disable-necko-wifi",
            "--disable-synth-speechd",
            "--without-wasm-sandboxed-libraries",
            "--disable-alsa",
            "--enable-pulseaudio",
            "--enable-dbus",
            "--with-system-zlib",
            "--with-system-icu",
            "--with-libclang-path=/usr/lib64",
            "--without-sysroot",
        ],
        cwd=obj_dir,
        env=env,
        check=True,
    )

    subprocess.run(["make", f"-j{jobs}"], cwd=obj_dir, env=env, check=True)
    subprocess.run(["make", f"DESTDIR={stg_dir}", "install"], cwd=obj_dir, env=env, check=True)

    for rel in ("usr/bin/firefox", "bin/firefox"):
        p = stg_dir / rel
        if p.exists() or p.is_symlink():
            p.unlink()

    bin_dir = stg_dir / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    wrapper = bin_dir / "firefox"
    wrapper.write_text(
        "#!/bin/sh\n"
        'export HOME="${HOME:-/var/lib/shell}"\n'
        'export MOZ_ENABLE_WAYLAND="${MOZ_ENABLE_WAYLAND:-1}"\n'
        'if [ -z "${TMPDIR:-}" ]; then\n'
        '  _ff_tmp="$HOME/.cache/tmp"\n'
        '  mkdir -p "$_ff_tmp" 2>/dev/null && export TMPDIR="$_ff_tmp"\n'
        "fi\n"
        'if [ -z "${WAYLAND_DISPLAY:-}" ]; then\n'
        '  _xdg="${XDG_RUNTIME_DIR:-$HOME/run}"\n'
        '  if [ -S "$_xdg/wayland-0" ]; then\n'
        '    export XDG_RUNTIME_DIR="$_xdg"\n'
        "    export WAYLAND_DISPLAY=wayland-0\n"
        '  elif [ -S /var/lib/wayland/wayland-0 ]; then\n'
        '    mkdir -p "$_xdg" 2>/dev/null && chmod 700 "$_xdg" 2>/dev/null\n'
        '    export XDG_RUNTIME_DIR="$_xdg"\n'
        "    export WAYLAND_DISPLAY=/var/lib/wayland/wayland-0\n"
        "  fi\n"
        "fi\n"
        'exec /lib/firefox/firefox "$@"\n',
        encoding="utf-8",
    )
    wrapper.chmod(0o755)

    pref_dir = stg_dir / "lib" / "firefox" / "defaults" / "pref"
    pref_dir.mkdir(parents=True, exist_ok=True)
    (pref_dir / "silt-prefs.js").write_text(
        "// Silt OS enforces strict W^X in EL1; keep content-process JIT code W^X.\n"
        'pref("javascript.options.content_process_write_protect_code", true);\n'
        'pref("datareporting.policy.dataSubmissionEnabled", false);\n'
        'pref("browser.shell.checkDefaultBrowser", false);\n'
        'pref("trailhead.firstrun.didSeeAboutWelcome", true);\n'
        'pref("browser.aboutwelcome.enabled", false);\n',
        encoding="utf-8",
    )

    branding_dir = src_dir / "browser" / "branding" / "official"
    pixmaps_dir = stg_dir / "usr" / "share" / "pixmaps"
    pixmaps_dir.mkdir(parents=True, exist_ok=True)
    icon_128 = branding_dir / "default128.png"
    if icon_128.is_file():
        (pixmaps_dir / "firefox.png").write_bytes(icon_128.read_bytes())
        (pixmaps_dir / "firefox.png").chmod(0o644)
    for sz in (16, 24, 32, 48, 64, 128, 256):
        src_icon = branding_dir / f"default{sz}.png"
        if src_icon.is_file():
            dst_dir = stg_dir / "usr" / "share" / "icons" / "hicolor" / f"{sz}x{sz}" / "apps"
            dst_dir.mkdir(parents=True, exist_ok=True)
            (dst_dir / "firefox.png").write_bytes(src_icon.read_bytes())
            (dst_dir / "firefox.png").chmod(0o644)

    apps_dir = stg_dir / "usr" / "share" / "applications"
    apps_dir.mkdir(parents=True, exist_ok=True)
    desktop = apps_dir / "firefox.desktop"
    desktop.write_text(
        "[Desktop Entry]\n"
        "Version=1.0\n"
        "Name=Firefox\n"
        "GenericName=Web Browser\n"
        "Comment=Browse the World Wide Web\n"
        "Exec=/bin/firefox %u\n"
        "Icon=/usr/share/pixmaps/firefox.png\n"
        "Terminal=false\n"
        "Type=Application\n"
        "MimeType=text/html;text/xml;application/xhtml+xml;x-scheme-handler/http;x-scheme-handler/https;\n"
        "StartupNotify=true\n"
        "StartupWMClass=firefox\n"
        "Categories=Network;WebBrowser;\n",
        encoding="utf-8",
    )
    desktop.chmod(0o644)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
