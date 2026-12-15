#!/usr/bin/env python3
"""Package Silt OS development headers, CRT objects, and static/dev libraries as silt-dev."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


def copy_tree(src: Path, dst: Path) -> None:
    if not src.exists():
        raise FileNotFoundError(f"missing source directory: {src}")
    dst.mkdir(parents=True, exist_ok=True)
    for item in src.iterdir():
        target = dst / item.name
        if item.is_symlink():
            if target.exists() or target.is_symlink():
                target.unlink()
            os.symlink(os.readlink(item), target)
        elif item.is_dir():
            copy_tree(item, target)
        else:
            if target.exists() or target.is_symlink():
                target.unlink()
            shutil.copy2(item, target)


def main() -> int:
    silt_root = Path(__file__).resolve().parent.parent

    ap = argparse.ArgumentParser(description="Package silt-dev .spkg")
    ap.add_argument("--version", default="1.2.5")
    ap.add_argument("--release", type=int, default=1)
    ap.add_argument("--silt-build", type=Path, default=silt_root / "build")
    ap.add_argument("--repo-dir", type=Path, default=None)
    ap.add_argument("--key", type=Path, default=silt_root / "tests" / "pkg" / "dev-signing-key.pem")
    args = ap.parse_args()

    silt_build = args.silt_build.resolve()
    sdk = silt_build / "sdk"
    repo_dir = (args.repo_dir or (silt_build / "ports-repo")).resolve()
    stage_base = silt_build / "ports-build" / "silt-dev"
    if stage_base.exists():
        shutil.rmtree(stage_base)

    stg = stage_base / "staging"
    inc_root = stg / "usr" / "share" / "silt-sdk" / "include"
    lib_root = stg / "lib"
    inc_root.mkdir(parents=True, exist_ok=True)
    lib_root.mkdir(parents=True, exist_ok=True)

    # 1. musl C headers
    musl_dir = silt_root / "vendor" / "musl-1.2.5"
    copy_tree(musl_dir / "include", inc_root)
    copy_tree(musl_dir / "arch" / "generic" / "bits", inc_root / "bits")
    copy_tree(musl_dir / "arch" / "aarch64" / "bits", inc_root / "bits")
    copy_tree(silt_build / "ports" / "musl" / "gen_inc" / "bits", inc_root / "bits")

    # 2. libc++ C++ headers
    cxx_v1 = sdk / "usr" / "include" / "c++" / "v1"
    if not cxx_v1.is_dir():
        raise FileNotFoundError(f"missing libc++ headers in SDK: {cxx_v1}")
    copy_tree(cxx_v1, inc_root / "c++" / "v1")

    # 3. Base library headers
    for src_hdr, dst_name in (
        (silt_root / "vendor" / "zlib-1.3.1" / "zlib.h", "zlib.h"),
        (silt_root / "vendor" / "zlib-1.3.1" / "zconf.h", "zconf.h"),
        (silt_root / "vendor" / "sqlite-amalgamation-3540100" / "sqlite3.h", "sqlite3.h"),
        (silt_root / "vendor" / "sqlite-amalgamation-3540100" / "sqlite3ext.h", "sqlite3ext.h"),
    ):
        if not src_hdr.is_file():
            raise FileNotFoundError(f"missing header: {src_hdr}")
        shutil.copy2(src_hdr, inc_root / dst_name)
    copy_tree(silt_root / "vendor" / "libressl-4.4.1" / "include" / "openssl", inc_root / "openssl")

    # 4. CRT objects, linker script, and static archives
    sdk_lib = sdk / "lib"
    lib_files = (
        "musl_crt0.o",
        "silt_musl_start.o",
        "libc.so",
        "libm.a",
        "libpthread.a",
        "librt.a",
        "libdl.a",
        "libutil.a",
        "libresolv.a",
        "libgcc.a",
        "libc++abi.a",
        "libunwind.a",
    )
    for fn in lib_files:
        src = sdk_lib / fn
        if not src.is_file():
            raise FileNotFoundError(f"missing SDK library/object: {src}")
        shutil.copy2(src, lib_root / fn)

    # 5. Unversioned LLD INPUT scripts (runtime .so.N belong to base/libcxx packages; Silt has no symlink())
    dev_linker_scripts = {
        "libc++.so": "INPUT(libc++.so.1)\n",
        "libz.so": "INPUT(libz.so.1)\n",
        "libcrypto.so": "INPUT(libcrypto.so.1)\n",
        "libssl.so": "INPUT(libssl.so.1)\n",
        "libsqlite3.so": "INPUT(libsqlite3.so.0)\n",
    }
    for link_name, script_text in dev_linker_scripts.items():
        script_path = lib_root / link_name
        script_path.write_text(script_text, encoding="utf-8")
        os.chmod(script_path, 0o644)

    symlinks_left = [p for p in stg.rglob("*") if p.is_symlink()]
    if symlinks_left:
        raise RuntimeError(f"unexpected symlinks in silt-dev staging: {symlinks_left}")

    manifest = {
        "name": "silt-dev",
        "version": args.version,
        "release": args.release,
        "arch": "aarch64",
        "summary": "Silt OS musl + libc++ development headers, CRT objects, and static archives",
        "license": "MIT",
        "provides": ["silt-dev"],
        "requires": ["silt-musl", "libcxx"],
        "conflicts": [],
    }
    manifest_path = stage_base / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    repo_dir.mkdir(parents=True, exist_ok=True)
    for old_spkg in repo_dir.glob("silt-dev-*.spkg"):
        old_spkg.unlink()
    out_spkg = repo_dir / f"silt-dev-{args.version}-{args.release}.spkg"

    subprocess.check_call(
        [
            sys.executable,
            str(silt_root / "tools" / "mkpkg.py"),
            "build",
            "--manifest",
            str(manifest_path),
            "--root",
            str(stg),
            "--key",
            str(args.key),
            "--out",
            str(out_spkg),
        ]
    )
    subprocess.check_call(
        [
            sys.executable,
            str(silt_root / "tools" / "mkpkg.py"),
            "repo",
            "--dir",
            str(repo_dir),
            "--key",
            str(args.key),
        ]
    )
    print(f"Packaged {out_spkg}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
