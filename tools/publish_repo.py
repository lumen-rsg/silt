#!/usr/bin/env python3
"""Build signed Silt .spkg packages from build/ and publish them to a remote repo."""

from __future__ import annotations

import argparse
import base64
import json
import os
from pathlib import Path
import re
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
        "requires": ["silt-musl"],
        "files": [("apps/vi/vi.elf", "bin/vi", 0o755)],
    },
    {
        "name": "silt-sysutils",
        "version": "0.1.0",
        "release": 1,
        "summary": "Silt OS system inspection and file utilities",
        "license": "MIT",
        "provides": ["silt-sysutils"],
        "requires": ["silt-musl"],
        "files": [
            ("apps/ps/ps.elf", "bin/ps", 0o755),
            ("apps/meminfo/meminfo.elf", "bin/meminfo", 0o755),
            ("apps/sysinfo/sysinfo.elf", "bin/sysinfo", 0o755),
            ("apps/uname/uname.elf", "bin/uname", 0o755),
            ("apps/id/id.elf", "bin/id", 0o755),
            ("apps/whoami/whoami.elf", "bin/whoami", 0o755),
            ("apps/true/true.elf", "bin/true", 0o755),
            ("apps/false/false.elf", "bin/false", 0o755),
            ("apps/fileutils/fileutils.elf", "bin/fileutils", 0o755),
        ],
    },
    {
        "name": "silt-wl-apps",
        "version": "0.1.0",
        "release": 2,
        "summary": "Silt OS Wayland client applications (wl-simple-shm, wl-term)",
        "license": "MIT",
        "provides": ["silt-wl-apps"],
        "requires": ["silt-wayland"],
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
        "requires": ["silt-musl"],
        "files": [("apps/pkg/pkg", "bin/pkg", 0o755)],
    },
    {
        "name": "silt-coreutils",
        "version": "9.9",
        "release": 1,
        "summary": "GNU Coreutils multi-call binary for Silt OS",
        "license": "GPL-3.0-or-later",
        "provides": ["silt-coreutils"],
        "requires": ["silt-musl"],
        "files": [("ports/coreutils/coreutils.elf", "bin/coreutils", 0o755)],
    },
    {
        "name": "silt-dash",
        "version": "0.5.12",
        "release": 1,
        "summary": "Debian Almquist shell (dash) for Silt OS",
        "license": "BSD-3-Clause",
        "provides": ["silt-dash", "sh"],
        "requires": ["silt-musl"],
        "files": [("ports/dash/dash.elf", "bin/dash", 0o755)],
    },
    {
        "name": "silt-openssh",
        "version": "10.2p1",
        "release": 1,
        "summary": "OpenSSH client and keygen utilities for Silt OS",
        "license": "BSD-2-Clause",
        "provides": ["silt-openssh"],
        "requires": ["silt-musl", "silt-libressl", "silt-zlib"],
        "files": [
            ("ports/openssh/ssh.elf", "bin/ssh", 0o755),
            ("ports/openssh/ssh-keygen.elf", "bin/ssh-keygen", 0o755),
        ],
    },
    {
        "name": "silt-weston",
        "version": "14.0.0",
        "release": 1,
        "summary": "Weston Wayland compositor and Silt launcher",
        "license": "MIT",
        "provides": ["silt-weston"],
        "requires": ["silt-wayland"],
        "files": [
            ("ports/weston/weston.elf", "bin/weston", 0o755),
            ("apps/waylandd/waylandd", "bin/waylandd", 0o755),
        ],
    },
    {
        "name": "silt-power",
        "version": "0.1.0",
        "release": 1,
        "summary": "Silt OS power management utilities (shutdown, reboot, poweroff, halt)",
        "license": "MIT",
        "provides": ["silt-power", "shutdown", "reboot", "poweroff", "halt"],
        "requires": ["silt-musl"],
        "files": [
            ("apps/power/shutdown.elf", "bin/shutdown", 0o755),
            ("apps/power/shutdown.elf", "bin/reboot", 0o755),
            ("apps/power/shutdown.elf", "bin/poweroff", 0o755),
            ("apps/power/shutdown.elf", "bin/halt", 0o755),
        ],
    },
]


def _version_sort_key(version: str, release: int) -> tuple[list[tuple[int, int | str]], int]:
    parts: list[tuple[int, int | str]] = []
    for tok in re.split(r"(\d+)", version):
        if not tok:
            continue
        if tok.isdigit():
            parts.append((0, int(tok)))
        else:
            parts.append((1, tok))
    return parts, int(release)


def _select_latest_port_packages(ports_repo: Path, skip_names: set[str]) -> list[tuple[str, Path]]:
    index_path = ports_repo / "index.json"
    if not index_path.is_file():
        return []
    index_data = json.loads(index_path.read_text(encoding="utf-8"))
    latest: dict[str, tuple[tuple[list[tuple[int, int | str]], int], str, Path]] = {}
    for entry in index_data.get("packages", []):
        name = entry.get("name", "")
        filename = entry.get("filename", "")
        if not name or not filename or name in skip_names:
            continue
        spkg_path = ports_repo / filename
        if not spkg_path.is_file():
            raise FileNotFoundError(f"Missing port archive referenced in index: {spkg_path}")
        key = _version_sort_key(str(entry.get("version", "")), int(entry.get("release", 0)))
        prev = latest.get(name)
        if prev is None or key > prev[0]:
            latest[name] = (key, filename, spkg_path)
    return [(fn, path) for _, fn, path in sorted(latest.values(), key=lambda item: item[1])]


def _derive_ed25519_pubkey_line(key_path: Path) -> str:
    proc = subprocess.run(
        ["openssl", "pkey", "-in", str(key_path), "-pubout", "-outform", "DER"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0 or len(proc.stdout) != 44:
        err = proc.stderr.decode("utf-8", "replace").strip()
        raise RuntimeError(f"Failed deriving Ed25519 public key from {key_path}: {err}")
    pub_b64 = base64.b64encode(proc.stdout[-32:]).decode("ascii")
    return f"ed25519:{pub_b64}"


def _resolve_signing_key(signing_key: Path | None, silt_source: Path, allow_dev_key: bool) -> Path:
    if signing_key is None:
        raise SystemExit(
            "ERROR: production signing key is required. Pass --signing-key /path/to/offline-prod-key.pem "
            "or set SILT_PROD_SIGNING_KEY (publish_repo.py never defaults to tests/pkg/dev-signing-key.pem)."
        )
    resolved_key = signing_key.expanduser().resolve()
    resolved_src = silt_source.expanduser().resolve()
    dev_key = (resolved_src / "tests/pkg/dev-signing-key.pem").resolve()

    is_in_repo = resolved_key == dev_key or resolved_key.is_relative_to(resolved_src)
    is_dev_named = "dev-signing-key" in resolved_key.name
    if (is_in_repo or is_dev_named) and not allow_dev_key:
        raise SystemExit(
            f"ERROR: refusing to publish with in-repo or dev signing key: {resolved_key}\n"
            "Store the production Ed25519 private key offline outside the git repository and pass it via "
            "--signing-key or SILT_PROD_SIGNING_KEY (use --allow-dev-key ONLY for local testing)."
        )
    if not resolved_key.is_file():
        raise FileNotFoundError(f"Signing key not found: {resolved_key}")
    return resolved_key


def main() -> None:
    default_source = Path(__file__).resolve().parent.parent
    env_key = os.environ.get("SILT_PROD_SIGNING_KEY", "").strip()

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--silt-source", type=Path, default=default_source)
    parser.add_argument("--silt-build", type=Path, default=None)
    parser.add_argument("--ports-repo", type=Path, default=None)
    parser.add_argument("--no-ports", action="store_true")
    parser.add_argument(
        "--signing-key",
        type=Path,
        default=Path(env_key) if env_key else None,
        help="Offline Ed25519 private signing key PEM (or set SILT_PROD_SIGNING_KEY)",
    )
    parser.add_argument(
        "--pub-key",
        type=Path,
        default=None,
        help="Public keys file to verify against and publish as keys.pub (default: <silt-source>/rootfs/etc/pkg/keys.pub)",
    )
    parser.add_argument(
        "--allow-dev-key",
        action="store_true",
        help="Explicitly allow an in-repo/dev signing key (local testing ONLY)",
    )
    parser.add_argument("--serial", type=int, default=None, help="Explicit monotonic repo index serial")
    parser.add_argument("--expires-days", type=int, default=30, help="Repo index validity in days (default: 30)")
    parser.add_argument(
        "--host",
        default=os.environ.get("SILT_REPO_HOST", ""),
        help="SSH rsync destination user@host (or set SILT_REPO_HOST)",
    )
    parser.add_argument(
        "--remote-dir",
        default=os.environ.get("SILT_REPO_REMOTE_DIR", "/srv/silt-repo/public"),
    )
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    silt_source = args.silt_source.expanduser().resolve()
    silt_build = (args.silt_build or (silt_source / "build")).expanduser().resolve()
    if not args.host:
        raise SystemExit("ERROR: --host (or SILT_REPO_HOST) is required.")

    mkpkg = silt_source / "tools/mkpkg.py"
    key = _resolve_signing_key(args.signing_key, silt_source, args.allow_dev_key)
    pub = (args.pub_key or (silt_source / "rootfs/etc/pkg/keys.pub")).expanduser().resolve()
    if not pub.is_file():
        raise FileNotFoundError(f"Public key file not found: {pub}")
    derived_pub = _derive_ed25519_pubkey_line(key)
    pub_lines = {
        line.strip()
        for line in pub.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.strip().startswith("#")
    }
    if derived_pub not in pub_lines:
        raise SystemExit(
            f"ERROR: signing key public key ({derived_pub}) does not match any entry in {pub}.\n"
            "Update rootfs/etc/pkg/keys.pub (or pass --pub-key) so clients trust this signing key."
        )

    web_dir = silt_source / "web/silt-repo"
    ports_repo = None if args.no_ports else (args.ports_repo or (silt_build / "ports-repo"))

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
                src = silt_build / src_rel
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

        if ports_repo is not None and ports_repo.is_dir():
            base_names = {pkg["name"] for pkg in PACKAGES}
            for filename, src_spkg in _select_latest_port_packages(ports_repo, base_names):
                shutil.copy2(src_spkg, arch_dir / filename)

        repo_cmd = [
            sys.executable,
            str(mkpkg),
            "repo",
            "--dir",
            str(arch_dir),
            "--key",
            str(key),
            "--expires-days",
            str(args.expires_days),
        ]
        if args.serial is not None:
            repo_cmd.extend(["--serial", str(args.serial)])
        subprocess.run(repo_cmd, check=True)

        subprocess.run(
            [
                "rsync",
                "-avz",
                *(["--dry-run"] if args.dry_run else []),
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
