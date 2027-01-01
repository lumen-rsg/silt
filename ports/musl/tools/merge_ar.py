#!/usr/bin/env python3
"""Merge static archive (.a) inputs into one output archive via `ar -M`."""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ar", required=True, help="Path to GNU ar or llvm-ar")
    parser.add_argument("--output", type=Path, required=True, help="Output .a path")
    parser.add_argument("inputs", type=Path, nargs="+", help="Input .a archives")
    args = parser.parse_args()

    out_path = args.output
    out_path.parent.mkdir(parents=True, exist_ok=True)
    if out_path.exists():
        out_path.unlink()

    lines = [f"CREATE {out_path}"]
    for lib in args.inputs:
        lines.append(f"ADDLIB {lib}")
    lines.extend(["SAVE", "END", ""])
    script = "\n".join(lines).encode("utf-8")

    subprocess.run([args.ar, "-M"], input=script, check=True)
    if not out_path.is_file() or out_path.stat().st_size == 0:
        raise RuntimeError(f"merged archive was not created: {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
