#!/usr/bin/env python3
"""Reject a process image that retains unresolved external symbols."""

from __future__ import annotations

import argparse
from pathlib import Path
import struct
import subprocess


def elf_is_dynamic(image: Path) -> tuple[bool, bytes | None]:
    data = image.read_bytes()
    if data[:6] != b"\x7fELF\x02\x01":
        return False, None
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    has_dynamic = False
    interp = None
    for i in range(e_phnum):
        p_type, _, p_offset, _, _, p_filesz, _, _ = struct.unpack_from(
            "<IIQQQQQQ", data, e_phoff + i * e_phentsize
        )
        if p_type == 2:
            has_dynamic = True
        elif p_type == 3:
            interp = data[p_offset : p_offset + p_filesz]
    return has_dynamic, interp


def nm_symbols(nm: str, flags: list[str], path: Path) -> list[tuple[str, str]]:
    out = subprocess.check_output([nm, *flags, str(path)], text=True)
    result: list[tuple[str, str]] = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2:
            result.append((parts[0], parts[1]))
        elif len(parts) == 3:
            result.append((parts[1], parts[2]))
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("image", type=Path)
    parser.add_argument("--nm", default="aarch64-none-elf-nm")
    parser.add_argument("--lib", action="append", default=[], type=Path)
    args = parser.parse_args()

    is_dyn, interp = elf_is_dynamic(args.image)
    if not is_dyn:
        result = subprocess.run(
            [args.nm, "--undefined-only", str(args.image)],
            check=True,
            capture_output=True,
            text=True,
        )
        unresolved = result.stdout.strip()
        if unresolved:
            print("static image retains unresolved symbols:")
            print(unresolved)
            return 1
        return 0

    if interp != b"/lib/ld-silt.so.1\x00":
        print(f"{args.image}: unexpected PT_INTERP {interp!r}")
        return 1

    defined: set[str] = set()
    for target in [args.image, *args.lib]:
        for kind, name in nm_symbols(args.nm, ["-D", "--defined-only"], target):
            if kind != "U":
                defined.add(name)

    missing: list[str] = []
    for target in [args.image, *args.lib]:
        for kind, name in nm_symbols(args.nm, ["-D", "--undefined-only"], target):
            if kind in ("w", "v"):
                continue
            if name not in defined:
                missing.append(f"{target.name}: {name}")

    if missing:
        print("dynamic closure retains unresolved symbols:")
        for item in missing:
            print(" ", item)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
