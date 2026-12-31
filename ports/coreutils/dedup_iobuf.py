#!/usr/bin/env python3
"""Rewrite multicall coreutils static IO_BUFSIZE buffers to share one .bss buffer."""

from __future__ import annotations

import argparse
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mode', required=True, choices=('fold', 'expand', 'cut'))
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    src = args.input.read_text(encoding='utf-8')
    replaced = 0

    if args.mode == 'fold':
        t1 = 'static char line_out[IO_BUFSIZE];'
        r1 = '#define line_out (silt_coreutils_iobuf.split.out)'
        t2 = 'static char line_in[IO_BUFSIZE];'
        r2 = '#define line_in (silt_coreutils_iobuf.split.in)'
        if t1 not in src or t2 not in src:
            raise RuntimeError(f'expected fold buffers not found in {args.input}')
        src = src.replace(t1, r1, 1).replace(t2, r2, 1)
        replaced = 2
    elif args.mode == 'expand':
        t1 = 'static char line_in[IO_BUFSIZE];'
        r1 = '#define line_in (silt_coreutils_iobuf.io)'
        if t1 not in src:
            raise RuntimeError(f'expected expand buffer not found in {args.input}')
        src = src.replace(t1, r1, 1)
        replaced = 1
    elif args.mode == 'cut':
        t1 = 'static char bytes_in[IO_BUFSIZE];'
        r1 = '#undef bytes_in\n#define bytes_in (silt_coreutils_iobuf.io)'
        t2 = 'static char bytes_in[IO_BUFSIZE+1];'
        r2 = '#undef bytes_in\n#define bytes_in (silt_coreutils_iobuf.io_plus1)'
        c1 = src.count(t1)
        c2 = src.count(t2)
        if c1 == 0 or c2 == 0:
            raise RuntimeError(f'expected cut buffers not found in {args.input} (c1={c1}, c2={c2})')
        src = src.replace(t1, r1).replace(t2, r2)
        replaced = c1 + c2

    assert replaced > 0
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(src, encoding='utf-8')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
