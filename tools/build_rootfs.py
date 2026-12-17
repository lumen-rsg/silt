#!/usr/bin/env python3
"""Assemble the deterministic Silt R0 root filesystem image."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--formatter", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--staging", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--app", action="append", nargs=2, default=[])
    parser.add_argument("--lib", action="append", nargs=2, default=[])
    parser.add_argument("--size-mib", type=int, default=0)
    args = parser.parse_args()

    if not args.formatter.is_file():
        raise FileNotFoundError(f"missing NevFS formatter: {args.formatter}")
    if not args.staging.is_dir():
        raise FileNotFoundError(f"missing rootfs staging directory: {args.staging}")
    manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
    if manifest.get("format") != "nevfs-v1":
        raise ValueError("Silt R0 requires the nevfs-v1 image format")
    size_mib = args.size_mib if args.size_mib > 0 else manifest.get("size_mib")
    if not isinstance(size_mib, int) or size_mib < 4 or size_mib > 2048:
        raise ValueError("rootfs size_mib must be an integer in [4, 2048]")

    expected_apps = manifest.get("applications")
    if not isinstance(expected_apps, list):
        raise ValueError("rootfs applications must be a JSON list")
    if any(not isinstance(name, str) or not name or "/" in name
           for name in expected_apps):
        raise ValueError("rootfs applications must be unique executable names")
    if (expected_apps != sorted(expected_apps)
            or len(set(expected_apps)) != len(expected_apps)):
        raise ValueError("rootfs applications must be sorted and unique")
    supplied = {name: Path(path) for name, path in args.app}
    if len(args.app) != len(expected_apps) or sorted(supplied) != expected_apps:
        raise ValueError("rootfs application inputs do not match manifest")
    missing = [str(path) for path in supplied.values() if not path.is_file()]
    if missing:
        raise FileNotFoundError("missing rootfs applications: " + ", ".join(missing))

    expected_libs = manifest.get("libraries", [])
    if not isinstance(expected_libs, list):
        raise ValueError("rootfs libraries must be a JSON list")
    if any(not isinstance(name, str) or not name or "/" in name
           for name in expected_libs):
        raise ValueError("rootfs libraries must be unique shared object names")
    if (expected_libs != sorted(expected_libs)
            or len(set(expected_libs)) != len(expected_libs)):
        raise ValueError("rootfs libraries must be sorted and unique")
    supplied_libs = {name: Path(path) for name, path in args.lib}
    if len(args.lib) != len(expected_libs) or sorted(supplied_libs) != expected_libs:
        raise ValueError("rootfs library inputs do not match manifest")
    missing_libs = [str(path) for path in supplied_libs.values() if not path.is_file()]
    if missing_libs:
        raise FileNotFoundError("missing rootfs libraries: " + ", ".join(missing_libs))

    required_paths = manifest.get("required_paths")
    if not isinstance(required_paths, list):
        raise ValueError("rootfs required_paths must be a JSON list")
    if any(not isinstance(path, str) or not path or path.startswith("/")
           or ".." in Path(path).parts for path in required_paths):
        raise ValueError("rootfs required_paths must be relative paths")
    if (required_paths != sorted(required_paths)
            or len(set(required_paths)) != len(required_paths)):
        raise ValueError("rootfs required_paths must be sorted and unique")
    staged_or_seeded = {
        "boot/etc/hello.txt",
        "etc/group",
        "etc/passwd",
        "etc/shadow",
    }
    staged_or_seeded.update(
        str(path.relative_to(args.staging))
        for path in sorted(args.staging.rglob("*")) if path.is_file()
    )
    absent = sorted(set(required_paths) - staged_or_seeded)
    if absent:
        raise FileNotFoundError("missing required rootfs paths: " + ", ".join(absent))

    command = [
        sys.executable,
        str(args.formatter),
        str(args.output),
        str(size_mib),
        "--populate",
        str(args.staging),
    ]
    if manifest.get('writable_tree'):
        command.append('--writable-tree')
    for name in expected_apps:
        command.extend(["--extra-app", name, str(supplied[name])])
    for name in expected_libs:
        command.extend(["--extra-lib", name, str(supplied_libs[name])])
    aliases = manifest.get('aliases', {})
    if not isinstance(aliases, dict):
        raise ValueError('rootfs aliases must be an object')
    for alias, target in sorted(aliases.items()):
        if (not isinstance(alias, str) or not alias or '/' in alias
                or alias in supplied or target not in supplied):
            raise ValueError('alias must name an existing application with an unused basename')
        command.extend(['--hardlink', 'bin/' + target, 'bin/' + alias])
    executable_paths = manifest.get('executable_paths', [])
    if (not isinstance(executable_paths, list) or executable_paths != sorted(set(executable_paths))
            or any(path not in required_paths for path in executable_paths)):
        raise ValueError('executable_paths must be sorted unique required paths')
    for path in executable_paths:
        command.extend(['--executable-path', path])
    environment = os.environ.copy()
    environment["SOURCE_DATE_EPOCH"] = "0"
    subprocess.run(command, check=True, env=environment)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
