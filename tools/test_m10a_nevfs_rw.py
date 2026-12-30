#!/usr/bin/env python3
"""Verify M10a native writable NevFS + virtio-blk persistence across QEMU reboot."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys

from test_m5c_service import RamQemuSession, SESSION_PROMPT, pick_free_port, run_cmd


class DiskQemuSession(RamQemuSession):
    def __init__(self, neva_tools: Path, kernel: Path, disk_img: Path,
                 smp: int, fwd_port: int, log_path: Path):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-nographic', '-kernel', str(kernel),
            '-drive', f'file={disk_img},format=raw,if=none,id=hd0',
            '-device', 'virtio-blk-device,drive=hd0',
            '-device', 'virtio-rng-device',
            '-netdev', f'user,id=net0,hostfwd=tcp:127.0.0.1:{fwd_port}-:22',
            '-device', 'virtio-net-device,netdev=net0',
        ]
        self._prepared_ctx = prepared_qemu_command(cmd, kernel)
        self._log_path = log_path
        self._log = None
        self._proc = None
        self.output = bytearray()


def build_48mib_disk(silt_source: Path, neva_source: Path,
                     silt_build: Path, out_img: Path) -> None:
    manifest = json.loads((silt_source / 'rootfs' / 'manifest.json').read_text(encoding='utf-8'))
    cmd = [
        sys.executable,
        str(silt_source / 'tools' / 'build_rootfs.py'),
        '--formatter', str(neva_source / 'tools' / 'mknevfs.py'),
        '--manifest', str(silt_source / 'rootfs' / 'manifest.json'),
        '--staging', str(silt_source / 'rootfs'),
        '--output', str(out_img),
        '--size-mib', '48',
    ]
    for app in manifest['applications']:
        if app == 'dash':
            p = silt_build / 'ports' / 'dash' / 'dash.elf'
        elif app == 'nsh':
            p = silt_build / 'apps' / 'nsh' / 'shell.elf'
        elif app in ('weston',):
            p = silt_build / 'ports' / 'weston' / 'weston.elf'
        elif app in ('ssh', 'sshd', 'ssh-keygen', 'sshd-auth', 'sshd-session'):
            p = silt_build / 'ports' / 'openssh' / f'{app}.elf'
        elif app == 'coreutils':
            p = silt_build / 'ports' / 'coreutils' / 'coreutils.elf'
        elif app == 'fileutils':
            p = silt_build / 'ports' / 'coreutils' / 'fileutils.elf'
        elif app.startswith('check-'):
            p = silt_build / 'tests' / 'apps' / f'{app}.elf'
        else:
            p = silt_build / 'apps' / app / f'{app}.elf'
            if not p.is_file():
                p = silt_build / 'apps' / app / app
        if not p.is_file():
            # Search build tree for any app not in standard subdirs (skip stale staging under ports-build)
            matches = [
                m for m in silt_build.rglob(f'{app}.elf')
                if m.is_file() and 'ports-build' not in m.parts
            ]
            if not matches:
                matches = [
                    m for m in silt_build.rglob(app)
                    if m.is_file() and 'ports-build' not in m.parts
                ]
            assert matches, f'missing {app}.elf in {silt_build}'
            p = matches[0]
        cmd.extend(['--app', app, str(p)])

    for lib in manifest['libraries']:
        matches = [
            m for m in silt_build.rglob(lib)
            if m.is_file() and 'ports-build' not in m.parts
        ]
        assert matches, f'missing {lib} in {silt_build}'
        cmd.extend(['--lib', lib, str(matches[0])])

    subprocess.run(cmd, check=True)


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
    print(f'[m10a-nevfs] Built 48 MiB multi-group NevFS disk: {disk_img}')

    # Boot 1: self-test + write persistent tree
    fwd1 = pick_free_port()
    s1 = DiskQemuSession(
        args.neva_source / 'tools', args.kernel, disk_img, args.smp, fwd1,
        args.output / 'qemu-boot1.log',
    )
    s1.start()
    try:
        if not s1.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('boot 1 did not reach shell prompt')
        assert b'SILT_WRITABLE_TREE: ready (nevfs native rw)' in s1.output, s1.output[-2000:]

        out_self = run_cmd(s1, '/bin/check-nevfs-rw --self-test /var/lib/shell/selftest',
                           'M10A_SELF', timeout=60)
        assert 'check-nevfs-rw: self-test PASS' in out_self, out_self
        print('[m10a-nevfs] Boot 1 self-test (256 KiB indirect, 45 entries, rename, fsync): PASS')

        out_wr = run_cmd(s1, '/bin/check-nevfs-rw --write /var/lib/shell/persist',
                         'M10A_WRITE', timeout=60)
        assert 'check-nevfs-rw: write PASS' in out_wr, out_wr
        run_cmd(s1, 'sync', 'M10A_SYNC', timeout=20)
        print('[m10a-nevfs] Boot 1 write + sync: PASS')
    finally:
        s1.kill()

    # Boot 2: verify persistence across full QEMU reboot
    fwd2 = pick_free_port()
    s2 = DiskQemuSession(
        args.neva_source / 'tools', args.kernel, disk_img, args.smp, fwd2,
        args.output / 'qemu-boot2.log',
    )
    s2.start()
    try:
        if not s2.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('boot 2 did not reach shell prompt')
        out_ver = run_cmd(s2, '/bin/check-nevfs-rw --verify /var/lib/shell/persist',
                          'M10A_VERIFY', timeout=60)
        assert 'check-nevfs-rw: verify PASS' in out_ver, out_ver
        print('[m10a-nevfs] Boot 2 reboot persistence verification: PASS')
    finally:
        s2.kill()


if __name__ == '__main__':
    main()
