#!/usr/bin/env python3
"""Verify M8b musl 1.2.5 + __silt_syscall (/lib/libmusl_silt.so.1 + /bin/check-musl) in SMP4 QEMU."""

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
        args.output / 'qemu-m8b.log',
    )
    session.start()
    try:
        if not session.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('guest did not reach shell prompt')
        print(run_cmd(session, 'ls -l /bin/check-musl /lib/libmusl_silt.so.1', 'M8B_LS', timeout=15))
        out = run_cmd(session, '/bin/check-musl', 'M8B_MUSL_OK', timeout=45)
        assert 'M8B_CHILD: PASS' in out, out
        assert 'M8B_MUSL_ALL: PASS' in out, out
        print('[m8b-musl] SMP4 /bin/check-musl: PASS')
    finally:
        session.kill()


if __name__ == '__main__':
    main()
