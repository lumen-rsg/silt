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
        'export MOZ_ENABLE_WAYLAND="${MOZ_ENABLE_WAYLAND:-1}"\n'
        'exec /lib/firefox/firefox "$@"\n',
        encoding="utf-8",
    )
    wrapper.chmod(0o755)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
