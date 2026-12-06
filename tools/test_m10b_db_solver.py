#!/usr/bin/env python3
"""Verify M10b SQLite 3.54.1 + libsolv 0.7.41 in SMP4 QEMU with reboot persistence."""

from __future__ import annotations

import argparse
from pathlib import Path

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession, build_48mib_disk


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--silt-build', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    silt_source = Path(__file__).resolve().parent.parent
    args.output.mkdir(parents=True, exist_ok=True)
    disk_img = args.output / 'nevfs-48m.img'
    build_48mib_disk(silt_source, args.neva_source.resolve(),
                     args.silt_build.resolve(), disk_img)

    # Boot 1: run check-libsolv + check-sqlite3 self-test + write persistent DB
    fwd1 = pick_free_port()
    s1 = DiskQemuSession(
        args.neva_source / 'tools', args.kernel, disk_img, args.smp, fwd1,
        args.output / 'qemu-boot1.log',
    )
    s1.start()
    try:
        if not s1.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('boot 1 did not reach shell prompt')

        out_solv = run_cmd(s1, '/bin/check-libsolv', 'M10B_SOLV', timeout=30)
        assert 'check-libsolv: PASS' in out_solv, out_solv
        print('[m10b] Boot 1 /bin/check-libsolv (SAT install/conflict/upgrade/erase): PASS')

        out_self = run_cmd(s1, '/bin/check-sqlite3 --self-test /var/lib/shell/selftest.db',
                           'M10B_SQL_SELF', timeout=45)
        assert 'check-sqlite3: self-test PASS' in out_self, out_self
        print('[m10b] Boot 1 /bin/check-sqlite3 --self-test (ACID + rollback): PASS')

        out_wr = run_cmd(s1, '/bin/check-sqlite3 --write /var/lib/shell/pkgdb.sqlite',
                         'M10B_SQL_WR', timeout=45)
        assert 'check-sqlite3: write PASS' in out_wr, out_wr
        run_cmd(s1, 'sync', 'M10B_SYNC', timeout=20)
        print('[m10b] Boot 1 /bin/check-sqlite3 --write + sync: PASS')
    finally:
        s1.kill()

    # Boot 2: verify SQLite DB integrity & committed rows survived reboot
    fwd2 = pick_free_port()
    s2 = DiskQemuSession(
        args.neva_source / 'tools', args.kernel, disk_img, args.smp, fwd2,
        args.output / 'qemu-boot2.log',
    )
    s2.start()
    try:
        if not s2.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('boot 2 did not reach shell prompt')

        out_ver = run_cmd(s2, '/bin/check-sqlite3 --verify /var/lib/shell/pkgdb.sqlite',
                          'M10B_SQL_VER', timeout=45)
        assert 'check-sqlite3: verify PASS' in out_ver, out_ver
        print('[m10b] Boot 2 /bin/check-sqlite3 --verify (reboot persistence): PASS')
    finally:
        s2.kill()


if __name__ == '__main__':
    main()
