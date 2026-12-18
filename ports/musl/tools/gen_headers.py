#!/usr/bin/env python3
"""Generate musl architecture headers (bits/alltypes.h, bits/syscall.h, version.h)."""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess


def write_if_changed(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_text(encoding='utf-8') == text:
        return
    path.write_text(text, encoding='utf-8')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--musl-dir', type=Path, required=True)
    parser.add_argument('--out-dir', type=Path, required=True)
    parser.add_argument('--arch', default='aarch64')
    parser.add_argument('--stamp', type=Path)
    args = parser.parse_args()

    musl = args.musl_dir.resolve()
    out = args.out_dir.resolve()
    arch_dir = musl / 'arch' / args.arch

    alltypes = subprocess.check_output(
        [
            'sed', '-f', str(musl / 'tools/mkalltypes.sed'),
            str(arch_dir / 'bits/alltypes.h.in'),
            str(musl / 'include/alltypes.h.in'),
        ],
        text=True,
    )
    write_if_changed(out / 'bits/alltypes.h', alltypes)

    syscall_in = (arch_dir / 'bits/syscall.h.in').read_text(encoding='utf-8')
    sys_lines = subprocess.check_output(
        ['sed', '-n', '-e', 's/__NR_/SYS_/p', str(arch_dir / 'bits/syscall.h.in')],
        text=True,
    )
    write_if_changed(out / 'bits/syscall.h', syscall_in + sys_lines)
    write_if_changed(out / 'version.h', '#define VERSION "1.2.5"\n')

    if args.stamp is not None:
        args.stamp.parent.mkdir(parents=True, exist_ok=True)
        args.stamp.write_text('ok\n', encoding='utf-8')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
