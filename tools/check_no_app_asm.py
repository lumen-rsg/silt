#!/usr/bin/env python3
"""Enforce Hard Rule #2: no assembly in Silt apps, services, or test apps."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

ASM_PATTERN = re.compile(r"\b(?:__asm__|__asm|asm)\b")
SCAN_DIRS = ("apps", "services", "tests/apps", "include", "shells", "libs", "libc", "ldso")
STRICT_EXTRA_SCAN_DIRS = ("tests", "ports")

# Explicit, audited allowlists strictly for arch/runtime glue outside apps/services/tests/apps.
# apps/, services/, tests/apps/, include/, and shells/ have ZERO allowlist.
ALLOWLISTED_ASM_PREFIXES = (
    "libs/libsilt/arch/",
    "libc/arch/",
    "ldso/arch/",
)
ALLOWLISTED_ASM_FILES = frozenset({
    "ldso/util.c",  # AArch64 guarded `yield` spin-wait hint
})
STRICT_ALLOWLISTED_ASM_PREFIXES = (
    "tests/arch/",
    "ports/musl/arch/",
    "ports/tcc/",
)
STRICT_ALLOWLISTED_ASM_FILES = frozenset({
    "ports/libffi/silt_tramp.S",
    "ports/musl/silt_sys/silt_ext.c",       # AArch64 guarded `yield` spin-wait hint
    "ports/musl/silt_sys/sys_time_misc.c",  # AArch64 guarded cntfrq_el0/cntpct_el0 clock read
})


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


def _is_allowlisted(rel_posix: str, strict: bool) -> bool:
    if rel_posix in ALLOWLISTED_ASM_FILES or any(
        rel_posix.startswith(prefix) for prefix in ALLOWLISTED_ASM_PREFIXES
    ):
        return True
    if strict and (
        rel_posix in STRICT_ALLOWLISTED_ASM_FILES
        or any(rel_posix.startswith(prefix) for prefix in STRICT_ALLOWLISTED_ASM_PREFIXES)
    ):
        return True
    return False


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
            if _is_allowlisted(rel_posix, strict):
                continue
            if path.suffix in (".S", ".s"):
                violations.append(f"{rel}: assembly file is forbidden in {rel_dir}/")
                continue
            if path.suffix not in (".c", ".h"):
                continue
            cleaned = strip_comments_and_literals(path.read_text(encoding="utf-8"))
            for lineno, line in enumerate(cleaned.splitlines(), start=1):
                if ASM_PATTERN.search(line):
                    violations.append(
                        f"{rel}:{lineno}: inline assembly is forbidden in {rel_dir}/"
                    )
    return violations


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--stamp", type=Path)
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Also scan tests/ and ports/ against the audited arch/runtime glue allowlist",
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
    print("silt-no-app-asm: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
