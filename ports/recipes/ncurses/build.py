#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess

KEEP_TERMINFO = {
    "alacritty",
    "ansi",
    "dumb",
    "eterm-color",
    "foot",
    "gnome",
    "gnome-256color",
    "linux",
    "rxvt",
    "rxvt-unicode",
    "rxvt-unicode-256color",
    "screen",
    "screen-256color",
    "tmux",
    "tmux-256color",
    "vt100",
    "vt102",
    "vt220",
    "vte",
    "vte-256color",
    "vte-direct",
    "xterm",
    "xterm-256color",
    "xterm-color",
    "xterm-direct",
    "xterm-kitty",
}


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    path_parts = [p for p in os.environ.get("PATH", "").split(os.pathsep) if p and Path(p).resolve() != (sdk / "bin").resolve()]
    host_path = os.pathsep.join(path_parts)
    tic_path = shutil.which("tic", path=host_path) or "/home/cv2/miniconda3/bin/tic"
    infocmp_path = shutil.which("infocmp", path=host_path) or str(Path(tic_path).parent / "infocmp")
    if not Path(tic_path).is_file():
        raise FileNotFoundError(f"host tic not found (checked {tic_path})")

    env = os.environ.copy()
    env["PATH"] = f"{Path(tic_path).parent}{os.pathsep}{env.get('PATH', '')}"
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["BUILD_CC"] = "/usr/bin/gcc"
    env["CC_FOR_BUILD"] = "/usr/bin/gcc"
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["CFLAGS"] = "-O2 -std=gnu17"
    env["CPPFLAGS"] = f"-I{sdk / 'usr' / 'include'}"
    env["LDFLAGS"] = f"-L{sdk / 'lib'}"
    env["TIC_PATH"] = tic_path
    env["INFOCMP_PATH"] = infocmp_path

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--mandir=/usr/share/man",
            "--with-shared",
            "--without-normal",
            "--without-debug",
            "--without-profile",
            "--without-ada",
            "--without-cxx",
            "--without-cxx-binding",
            "--without-tests",
            "--enable-widec",
            "--enable-overwrite",
            "--enable-pc-files",
            "--with-pkg-config-libdir=/lib/pkgconfig",
            "--disable-stripping",
            "--with-build-cc=/usr/bin/gcc",
            "--with-default-terminfo-dir=/usr/share/terminfo",
            "--with-fallbacks=xterm,xterm-256color,vt100,vt220,linux,dumb",
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )

    subprocess.run(["make", f"-j{jobs}"], cwd=bld_dir, env=env, check=True)
    subprocess.run(["make", "install", f"DESTDIR={stg_dir}"], cwd=bld_dir, env=env, check=True)

    # Provide SDK symlinks so -lncurses / -ltinfo / -ltinfow resolve to libncursesw.so.6.
    lib_dir = stg_dir / "lib"
    soname_libs = sorted(lib_dir.glob("libncursesw.so.*"))
    if not soname_libs:
        raise RuntimeError("libncursesw shared library missing from staging/lib")
    for alias in ("libncurses.so", "libtinfo.so", "libtinfow.so", "libcurses.so"):
        dst = lib_dir / alias
        if not dst.exists() and not dst.is_symlink():
            dst.symlink_to("libncursesw.so.6")

    pc_dir = lib_dir / "pkgconfig"
    if (pc_dir / "ncursesw.pc").is_file():
        for alias in ("ncurses.pc", "tinfo.pc", "tinfow.pc"):
            dst = pc_dir / alias
            if not dst.exists() and not dst.is_symlink():
                dst.symlink_to("ncursesw.pc")

    # Prune terminfo database to essential terminal types so NevFS stays compact.
    terminfo_dir = stg_dir / "usr" / "share" / "terminfo"
    if terminfo_dir.is_dir():
        for entry in list(terminfo_dir.rglob("*")):
            if entry.is_file() or entry.is_symlink():
                if entry.name not in KEEP_TERMINFO:
                    entry.unlink()
        for sub in sorted(terminfo_dir.iterdir()):
            if sub.is_dir() and not any(sub.iterdir()):
                sub.rmdir()

    tabset_dir = stg_dir / "usr" / "share" / "tabset"
    if tabset_dir.is_dir():
        shutil.rmtree(tabset_dir)

    for required in (
        stg_dir / "bin" / "clear",
        stg_dir / "bin" / "tput",
        stg_dir / "bin" / "infocmp",
        stg_dir / "usr" / "share" / "terminfo" / "x" / "xterm-256color",
    ):
        if not required.exists():
            raise RuntimeError(f"missing expected ncurses artifact: {required}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
