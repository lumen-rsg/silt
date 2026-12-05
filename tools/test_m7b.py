#!/usr/bin/env python3
"""Verify M7b Wayland core libraries (libffi, libwayland, libxkbcommon) in SMP4 QEMU."""

from __future__ import annotations

import argparse
from pathlib import Path

from test_m5c_service import RamQemuSession, SESSION_PROMPT, pick_free_port, run_cmd


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    fwd_port = pick_free_port()
    session = RamQemuSession(
        args.neva_source / 'tools', args.kernel, args.smp, fwd_port,
        args.output / 'qemu.log',
    )
    session.start()
    try:
        if not session.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('guest did not reach shell prompt')
        out = run_cmd(session, '/bin/check-m7b', 'M7B_EXIT', timeout=45)
        assert 'M7B_FFI: PASS' in out, out
        assert 'M7B_WAYLAND_SHM: PASS' in out, out
        assert 'M7B_XKB: PASS' in out, out
        assert 'M7B_ALL: PASS' in out, out
        print('[m7b] SMP4 /bin/check-m7b: PASS')
    finally:
        session.kill()


if __name__ == '__main__':
    main()
