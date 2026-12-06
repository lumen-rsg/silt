#!/usr/bin/env python3
"""Verify M9b upstream Weston 14.0.0 headless + pixman + kiosk-shell in SMP4 QEMU."""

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
        args.output / 'qemu-m9b.log',
    )
    session.start()
    try:
        if not session.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('guest did not reach shell prompt')

        ver = run_cmd(session, '/bin/weston --version', 'M9B_VER', timeout=30)
        assert 'weston 14.0.0' in ver, ver
        print('[m9b-weston] /bin/weston --version: PASS')

        pix_out = run_cmd(session, '/bin/check-pixman', 'M9B_PIX', timeout=25)
        assert 'check-pixman: PASS' in pix_out and 'M9B_PIX:0' in pix_out, pix_out
        print('[m9b-weston] /bin/check-pixman: PASS')

        run_cmd(session, 'unset WAYLAND_DISPLAY; export XDG_RUNTIME_DIR=/tmp', 'M9B_ENV', timeout=15)
        run_cmd(
            session,
            'weston --no-config -B headless --renderer=pixman --shell=kiosk-shell.so -S wt & P=$!',
            'M9B_BG',
            timeout=15,
        )
        run_cmd(session, 'sleep 3', 'M9B_WAIT', timeout=15)

        client_out = run_cmd(
            session,
            'WAYLAND_DISPLAY=wt wl-simple-shm --frames 5',
            'M9B_SHM',
            timeout=30,
        )
        assert 'WL_SIMPLE_SHM_COMMITTED: 320x240' in client_out, client_out
        assert 'M9B_SHM:0' in client_out, client_out
        print('[m9b-weston] wl-simple-shm client on Weston: PASS')

        run_cmd(
            session,
            'kill $P 2>/dev/null; sleep 1; true',
            'M9B_STOP',
            timeout=20,
        )
        full_out = session.output.decode('utf-8', errors='replace')
        assert "Loading module '/lib/headless-backend.so'" in full_out, full_out
        assert 'Using Pixman renderer' in full_out, full_out
        assert "Loading module '/lib/kiosk-shell.so'" in full_out, full_out
        assert 'caught signal 15' in full_out, full_out
        print('[m9b-weston] SMP4 Weston 14.0.0 headless+pixman+kiosk-shell: PASS')
    finally:
        session.kill()


if __name__ == '__main__':
    main()
