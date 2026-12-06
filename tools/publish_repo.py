#!/usr/bin/env python3
"""Build signed Silt .spkg packages from build/ and publish them to a remote repo."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


PACKAGES = [
    {
        "name": "silt-vi",
        "version": "0.1.0",
        "release": 1,
        "summary": "Minimal vi-compatible text editor for Silt OS",
        "license": "BSD-2-Clause",
        "provides": ["silt-vi", "vi"],
        "requires": [],
        "files": [("apps/vi/vi.elf", "bin/vi", 0o755)],
    },
    {
        "name": "silt-sysutils",
        "version": "0.1.0",
        "release": 1,
        "summary": "Silt OS system inspection utilities (ps, meminfo, sysinfo, uname)",
        "license": "MIT",
        "provides": ["silt-sysutils"],
        "requires": [],
        "files": [
            ("apps/ps/ps.elf", "bin/ps", 0o755),
            ("apps/meminfo/meminfo.elf", "bin/meminfo", 0o755),
            ("apps/sysinfo/sysinfo.elf", "bin/sysinfo", 0o755),
            ("apps/uname/uname.elf", "bin/uname", 0o755),
        ],
    },
    {
        "name": "silt-wl-apps",
        "version": "0.1.0",
        "release": 1,
        "summary": "Silt OS Wayland client applications (wl-simple-shm, wl-term)",
        "license": "MIT",
        "provides": ["silt-wl-apps"],
        "requires": [],
        "files": [
            ("apps/wl-simple-shm/wl-simple-shm", "bin/wl-simple-shm", 0o755),
            ("apps/wl-term/wl-term", "bin/wl-term", 0o755),
        ],
    },
    {
        "name": "silt-pkg",
        "version": "0.1.0",
        "release": 1,
        "summary": "Silt OS transactional package manager CLI",
        "license": "MIT",
        "provides": ["silt-pkg", "pkg"],
        "requires": [],
        "files": [("apps/pkg/pkg", "bin/pkg", 0o755)],
    },
]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    parser.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    parser.add_argument("--host", default="cv2@192.168.1.100")
    parser.add_argument("--remote-dir", default="/srv/silt-repo/public")
    args = parser.parse_args()

    mkpkg = args.silt_source / "tools/mkpkg.py"
    key = args.silt_source / "tests/pkg/dev-signing-key.pem"
    pub = args.silt_source / "rootfs/etc/pkg/keys.pub"
    web_dir = args.silt_source / "web/silt-repo"

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_root = td_path / "public"
        arch_dir = repo_root / "aarch64"
        arch_dir.mkdir(parents=True)
        shutil.copy2(pub, repo_root / "keys.pub")
        if web_dir.is_dir():
            shutil.copy2(web_dir / "index.html", repo_root / "index.html")
            if (web_dir / "assets").is_dir():
                shutil.copytree(web_dir / "assets", repo_root / "assets")

        for pkg in PACKAGES:
            pkg_root = td_path / f"root-{pkg['name']}"
            for src_rel, dst_rel, mode in pkg["files"]:
                src = args.silt_build / src_rel
                if not src.is_file():
                    raise FileNotFoundError(f"Missing built binary: {src}")
                dst = pkg_root / dst_rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
                os.chmod(dst, mode)

            manifest_path = td_path / f"{pkg['name']}.json"
            manifest_path.write_text(
                json.dumps(
                    {
                        "name": pkg["name"],
                        "version": pkg["version"],
                        "release": pkg["release"],
                        "arch": "aarch64",
                        "summary": pkg["summary"],
                        "license": pkg["license"],
                        "provides": pkg["provides"],
                        "requires": pkg["requires"],
                        "conflicts": [],
                    }
                ),
                encoding="utf-8",
            )
            out_spkg = arch_dir / f"{pkg['name']}-{pkg['version']}-{pkg['release']}.spkg"
            subprocess.run(
                [
                    sys.executable,
                    str(mkpkg),
                    "build",
                    "--manifest",
                    str(manifest_path),
                    "--root",
                    str(pkg_root),
                    "--key",
                    str(key),
                    "--out",
                    str(out_spkg),
                ],
                check=True,
            )

        subprocess.run(
            [sys.executable, str(mkpkg), "repo", "--dir", str(arch_dir), "--key", str(key)],
            check=True,
        )

        subprocess.run(
            [
                "rsync",
                "-avz",
                "--delete",
                "--exclude=assets/nunito-latin.woff2",
                "--chmod=D755,F644",
                f"{repo_root}/",
                f"{args.host}:{args.remote_dir}/",
            ],
            check=True,
        )


if __name__ == "__main__":
    main()
