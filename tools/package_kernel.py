#!/usr/bin/env python3
"""Package neva.elf as a signed neva-kernel .spkg carrying /boot/neva.elf."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def git_rev(repo_dir: Path) -> str:
    try:
        return subprocess.check_output(
            ["git", "-C", str(repo_dir), "rev-parse", "--short", "HEAD"],
            text=True,
        ).strip()
    except Exception:
        return "unknown"


def main() -> int:
    silt_root = Path(__file__).resolve().parent.parent
    neva_root = silt_root.parent / "neva-microkernel"

    ap = argparse.ArgumentParser(description="Package neva.elf into neva-kernel .spkg")
    ap.add_argument("--elf", default=str(neva_root / "build-silt-external" / "neva.elf"))
    ap.add_argument("--version", default="0.1.0")
    ap.add_argument("--release", type=int, default=1)
    ap.add_argument("--out-dir", default=str(silt_root / "build" / "ports-repo"))
    ap.add_argument("--stage-dir", default=str(silt_root / "build" / "ports-build" / "neva-kernel"))
    ap.add_argument("--key", default=str(silt_root / "tests" / "pkg" / "dev-signing-key.pem"))
    args = ap.parse_args()

    elf_path = Path(args.elf).resolve()
    if not elf_path.is_file():
        print(f"error: kernel ELF not found: {elf_path}", file=sys.stderr)
        return 1

    stage_base = Path(args.stage_dir)
    if stage_base.exists():
        shutil.rmtree(stage_base)
    root_dir = stage_base / "staging"
    boot_dir = root_dir / "boot"
    boot_dir.mkdir(parents=True, exist_ok=True)

    dst_elf = boot_dir / "neva.elf"
    shutil.copy2(elf_path, dst_elf)
    os.chmod(dst_elf, 0o644)

    elf_hash = sha256_file(dst_elf)
    neva_rev = git_rev(neva_root)
    silt_rev = git_rev(silt_root)
    release_txt = (
        f"name=neva-kernel\n"
        f"version={args.version}\n"
        f"release={args.release}\n"
        f"arch=aarch64\n"
        f"neva_rev={neva_rev}\n"
        f"silt_rev={silt_rev}\n"
        f"sha256={elf_hash}\n"
    )
    rel_file = boot_dir / "neva-kernel.release"
    rel_file.write_text(release_txt, encoding="utf-8")
    os.chmod(rel_file, 0o644)

    manifest = {
        "name": "neva-kernel",
        "version": args.version,
        "release": args.release,
        "arch": "aarch64",
        "summary": "Neva ARM64 microkernel ELF image (/boot/neva.elf)",
        "license": "MIT",
        "provides": ["neva-kernel"],
        "requires": [],
        "conflicts": [],
    }
    manifest_path = stage_base / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    out_spkg = out_dir / f"neva-kernel-{args.version}-{args.release}.spkg"

    subprocess.check_call(
        [
            sys.executable,
            str(silt_root / "tools" / "mkpkg.py"),
            "build",
            "--manifest",
            str(manifest_path),
            "--root",
            str(root_dir),
            "--key",
            args.key,
            "--out",
            str(out_spkg),
        ]
    )
    print(f"Packaged {out_spkg} (neva.elf sha256={elf_hash[:16]}...)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
