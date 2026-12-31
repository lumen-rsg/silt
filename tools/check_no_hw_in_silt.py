#!/usr/bin/env python3
"""Enforce Hard Rule #3: no hardware drivers or raw hardware-delegation ABI in Silt."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

SCAN_DIRS = ("apps", "services", "tests/apps", "libs", "libc", "ldso", "include", "shells", "rootfs")
STRICT_EXTRA_SCAN_DIRS = ("tests", "ports")

INCLUDE_DEVICE_ABI_RE = re.compile(r'^\s*#\s*include\s*["<]device_abi\.h[">]')
FORBIDDEN_C_TOKENS_RE = re.compile(
    r"\b(?:"
    r"NEVA_OBJECT_TYPE_DEVICE_CATALOG"
    r"|NEVA_OBJECT_TYPE_DEVICE"
    r"|NEVA_OBJECT_TYPE_IRQ"
    r"|NEVA_OBJECT_TYPE_MMIO_REGION"
    r"|NEVA_OBJECT_TYPE_DMA_DOMAIN"
    r"|NEVA_OBJECT_TYPE_DMA_BUFFER"
    r"|DEVICE_CATALOG_RPC_[A-Z0-9_]*"
    r"|DEVICE_RPC_OPEN_MMIO"
    r"|DEVICE_RPC_OPEN_IRQ"
    r"|DEVICE_RPC_OPEN_DMA_DOMAIN"
    r"|DEVICE_RPC_RESET"
    r"|DEVICE_RPC_REMOVE"
    r"|MMIO_RPC_[A-Z0-9_]*"
    r"|IRQ_RPC_[A-Z0-9_]*"
    r"|DMA_DOMAIN_RPC_[A-Z0-9_]*"
    r"|DMA_BUFFER_RPC_[A-Z0-9_]*"
    r"|neva_mmio_read32"
    r"|neva_mmio_write32"
    r")\b"
)


def strip_comments(source: str) -> str:
    out: list[str] = []
    i = 0
    n = len(source)
    while i < n:
        c = source[i]
        nxt = source[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            out.append("  ")
            i += 2
            while i < n and source[i] != "\n":
                i += 1
        elif c == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i + 1 < n and not (source[i] == "*" and source[i + 1] == "/"):
                if source[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def strip_comments_and_literals(source: str) -> str:
    out: list[str] = []
    i = 0
    n = len(source)
    while i < n:
        c = source[i]
        nxt = source[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            out.append("  ")
            i += 2
            while i < n and source[i] != "\n":
                i += 1
        elif c == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i + 1 < n and not (source[i] == "*" and source[i + 1] == "/"):
                if source[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        elif c == '"' or c == "'":
            quote = c
            out.append(" ")
            i += 1
            while i < n:
                if source[i] == "\\" and i + 1 < n:
                    if source[i + 1] == "\n":
                        out.append("\n")
                    i += 2
                elif source[i] == quote:
                    i += 1
                    break
                else:
                    if source[i] == "\n":
                        out.append("\n")
                    i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def check_tree(root: Path, *, strict: bool = False) -> list[str]:
    violations: list[str] = []
    scan_dirs = SCAN_DIRS + (STRICT_EXTRA_SCAN_DIRS if strict else ())
    seen: set[str] = set()
    for rel_dir in scan_dirs:
        base = root / rel_dir
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file():
                continue
            rel = path.relative_to(root)
            rel_posix = rel.as_posix()
            if rel_posix in seen:
                continue
            seen.add(rel_posix)
            if path.suffix == ".unit":
                text = path.read_text(encoding="utf-8")
                for lineno, line in enumerate(text.splitlines(), start=1):
                    if "bootstrap.devices" in line:
                        violations.append(
                            f"{rel}:{lineno}: bootstrap.devices is forbidden in {rel_dir}/"
                        )
                continue
            allowed_suffixes = (".c", ".h", ".S", ".s") if strict else (".c", ".h")
            if path.suffix not in allowed_suffixes:
                continue
            raw = path.read_text(encoding="utf-8")
            no_comments = strip_comments(raw)
            for lineno, line in enumerate(no_comments.splitlines(), start=1):
                if INCLUDE_DEVICE_ABI_RE.search(line):
                    violations.append(
                        f"{rel}:{lineno}: #include device_abi.h is forbidden in {rel_dir}/"
                    )
            cleaned = strip_comments_and_literals(raw)
            for lineno, line in enumerate(cleaned.splitlines(), start=1):
                match = FORBIDDEN_C_TOKENS_RE.search(line)
                if match:
                    violations.append(
                        f"{rel}:{lineno}: forbidden hardware token {match.group(0)} in {rel_dir}/"
                    )
    return violations


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--stamp", type=Path)
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Also scan tests/, ports/, and assembly sources for raw hardware ABI leaks",
    )
    args = parser.parse_args()

    violations = check_tree(args.root, strict=args.strict)
    if violations:
        for item in violations:
            print(item, file=sys.stderr)
        return 1

    if args.stamp is not None:
        args.stamp.parent.mkdir(parents=True, exist_ok=True)
        args.stamp.write_text("ok\n", encoding="utf-8")
    print("silt-no-hw-in-silt: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
