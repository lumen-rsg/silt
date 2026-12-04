#!/usr/bin/env python3
"""Verify GNU C2b-2a ls and cp against Linux reference in QEMU."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import shlex
import subprocess
import sys
import time
from release_boot import await_session, SESSION_PROMPT
from test_d5_image import Image


class RamQemuSession:
    """QemuSession-compatible wrapper for silt-ram kernels."""
    def __init__(self, neva_tools: Path, kernel: Path, smp: int, log_path: Path):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        self._prepared_ctx = prepared_qemu_command(
            ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'cortex-a72',
             '-smp', str(smp), '-m', '256M', '-nographic', '-kernel', str(kernel)],
            kernel,
        )
        self._log_path = log_path
        self._log = None
        self._proc = None
        self.output = bytearray()

    def start(self):
        self._log = self._log_path.open('wb')
        cmd = self._prepared_ctx.__enter__()
        self._proc = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def read_until(self, marker: bytes, timeout: float = 60, start_offset: int = 0) -> bool:
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if marker in self.output[start_offset:]:
                return True
            if select.select([self._proc.stdout], [], [], 0.1)[0]:
                chunk = self._proc.stdout.read1(65536)
                if not chunk:
                    break
                self.output.extend(chunk)
                self._log.write(chunk)
                self._log.flush()
                if b'PANIC_RECORD' in chunk or b'Synchronous Abort' in chunk:
                    raise RuntimeError('kernel exception: ' + repr(self.output[-2000:]))
        return marker in self.output[start_offset:]

    def send(self, text: str):
        self._proc.stdin.write(text.encode() + b'\r')
        self._proc.stdin.flush()

    def kill(self):
        try:
            if self._proc:
                self._proc.terminate()
                self._proc.wait(timeout=10)
        finally:
            if self._log:
                self._log.close()
            self._prepared_ctx.__exit__(None, None, None)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reference', type=Path, default=Path('build/coreutils-reference/build/src'))
    parser.add_argument('--neva-source', type=Path, default=Path('../neva-microkernel'))
    parser.add_argument('--neva-build', type=Path, default=Path('../neva-microkernel/build-meson'))
    parser.add_argument('--kernel', type=Path, default=None)
    parser.add_argument('--rootfs', type=Path, default=Path('build/silt-rootfs.img'))
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    rootfs_bytes = args.rootfs.read_bytes()
    boot_image = Image(args.rootfs)
    boot_files = {}
    for rel in ('boot/c1/empty', 'boot/c1/lines', 'boot/c1/binary'):
        boot_files[rel] = boot_image.contents(boot_image.lookup('/' + rel))

    env = dict(os.environ)
    env['LC_ALL'] = 'C'
    env['TZ'] = 'UTC0'

    if args.kernel is not None:
        session = RamQemuSession(args.neva_source / 'tools', args.kernel.resolve(),
                                 args.smp, args.output / 'uart.log')
    else:
        sys.path.insert(0, str(args.neva_source / 'tools'))
        from test_d5_dash import QemuSession
        session = QemuSession(args.neva_build / 'neva.elf', args.rootfs,
                              args.output / 'uart.log', args.smp)

    results = []
    try:
        session.start()
        if args.kernel is not None:
            assert session.read_until(SESSION_PROMPT, 120), 'shell prompt timeout'
        else:
            await_session(session)

        def run(command: str, framed: bool = True):
            if framed:
                line = f"{command}; r=$?; printf '\\nC2B2_STATUS=%s\\n' \"$r\""
            else:
                line = command
            assert len(line.encode()) <= 126, f'command too long ({len(line)}): {line}'
            start = len(session.output)
            session.send(line)
            if framed:
                assert session.read_until(b'C2B2_STATUS=', 60, start), f'missing status for {command}'
                assert session.read_until(SESSION_PROMPT, 60, start), f'missing prompt for {command}'
                chunk = bytes(session.output[start:])
                m = re.search(rb'\nC2B2_STATUS=(\d+)\r?\n', chunk)
                assert m, f'bad status line for {command}: {chunk!r}'
                status = int(m.group(1))
                after_cmd = chunk.split(b'\n', 1)[1] if b'\n' in chunk else chunk
                body = bytearray(after_cmd[:m.start() - (len(chunk) - len(after_cmd))].replace(b'\r\n', b'\n'))
                if not body.endswith(b'\n') and body:
                    pass
                elif chunk[m.start():m.start() + 1] == b'\n' and body.endswith(b'\n'):
                    pass
                return bytes(body), status
            else:
                assert session.read_until(SESSION_PROMPT, 60, start), f'missing prompt for {command}'
                return b'', 0

        def check_exact(name: str, command: str, expected: bytes, expected_status: int = 0, digest: bool = False):
            body, status = run(command)
            if digest:
                body_cmp = hashlib.sha256(body).hexdigest().encode()
                exp_cmp = hashlib.sha256(expected).hexdigest().encode()
            else:
                body_cmp, exp_cmp = body, expected
            assert body_cmp == exp_cmp and status == expected_status, (name, body_cmp, status, exp_cmp, expected_status)
            results.append({'name': name, 'status': status, 'ok': True})
            print(f'PASS {name}', flush=True)

        def ref_check(name: str, utility: str, arguments: list[str], command: str, expected_status: int = 0):
            res = subprocess.run([str(args.reference / utility), *arguments],
                                 capture_output=True, env=env, check=False)
            assert res.returncode == expected_status, (name, res.returncode, res.stderr)
            check_exact(name, command, res.stdout, expected_status=expected_status)

        run('D=/var/lib/shell/c2b2', framed=False)
        run('/bin/rm -rf $D && /bin/mkdir -p $D/sub', framed=False)
        run('printf "hello\\n" > $D/a && printf "0123456789\\n" > $D/b && printf "x\\n" > $D/.hid', framed=False)
        run('printf "z\\n" > $D/sub/c', framed=False)

        # ls tests
        check_exact('ls-pipe', '/bin/ls $D | /bin/cat', b'a\nb\nsub\n', 0)
        check_exact('ls-1', '/bin/ls -1 $D', b'a\nb\nsub\n', 0)
        check_exact('ls-a', '/bin/ls -1a $D', b'.hid\na\nb\nsub\n', 0)
        check_exact('ls-A', '/bin/ls -1A $D', b'.hid\na\nb\nsub\n', 0)
        check_exact('ls-d', '/bin/ls -d $D', b'/var/lib/shell/c2b2\n', 0)
        check_exact('ls-F', '/bin/ls -1F $D', b'a\nb\nsub/\n', 0)
        check_exact('ls-r', '/bin/ls -1r $D', b'sub\nb\na\n', 0)
        check_exact('ls-S', '/bin/ls -1S $D', b'b\na\nsub\n', 0)
        check_exact('ls-ignore', '/bin/ls -1 -I "b*" $D', b'a\nsub\n', 0)
        check_exact('ls-m', '/bin/ls -m $D', b'a, b, sub\n', 0)
        check_exact('ls-color-never', '/bin/ls -1 --color=never $D', b'a\nb\nsub\n', 0)
        check_exact('ls-R', '/bin/ls -1R $D',
                    b'/var/lib/shell/c2b2:\na\nb\nsub\n\n/var/lib/shell/c2b2/sub:\nc\n', 0)
        check_exact('ls-file', '/bin/ls $D/a', b'/var/lib/shell/c2b2/a\n', 0)
        check_exact('ls-missing', '/bin/ls $D/missing 2>/dev/null', b'', 2)

        # ls -i (verify numeric inode prefix + name)
        body_i, st_i = run('/bin/ls -1i $D')
        assert st_i == 0 and re.match(rb'^\d+ a\n\d+ b\n\d+ sub\n$', body_i), (st_i, body_i)
        results.append({'name': 'ls-i', 'status': st_i, 'ok': True})
        print('PASS ls-i', flush=True)

        # ls -lh (human sizes + root owner/group)
        body_lh, st_lh = run('/bin/ls -lh $D/b')
        assert st_lh == 0 and b'root' in body_lh and b' 11 ' in body_lh, (st_lh, body_lh)
        results.append({'name': 'ls-lh', 'status': st_lh, 'ok': True})
        print('PASS ls-lh', flush=True)

        # ls -ld writable dir vs read-only /bin
        body_wd, st_wd = run('/bin/ls -ld $D')
        assert st_wd == 0 and body_wd.startswith(b'drwxr-xr-x') and b'root' in body_wd, (st_wd, body_wd)
        results.append({'name': 'ls-l-writable-dir', 'status': st_wd, 'ok': True})
        print('PASS ls-l-writable-dir', flush=True)

        body_ro, st_ro = run('/bin/ls -ld /bin')
        assert st_ro == 0 and body_ro.startswith(b'dr-xr-xr-x') and b'root' in body_ro, (st_ro, body_ro)
        results.append({'name': 'ls-l-ro-dir', 'status': st_ro, 'ok': True})
        print('PASS ls-l-ro-dir', flush=True)

        # Differential ls against Linux reference on /boot/c1
        ref_check('ls-ref-boot-c1', 'ls', ['-1', 'rootfs/boot/c1'], '/bin/ls -1 /boot/c1')
        ref_check('ls-ref-boot-c1-rS', 'ls', ['-1rS', 'rootfs/boot/c1'], '/bin/ls -1rS /boot/c1')

        # cp tests
        check_exact('cp-basic', '/bin/cp $D/a $D/c && /bin/cat $D/c', b'hello\n', 0)
        check_exact('cp-trunc', '/bin/cp $D/a $D/b && /bin/cat $D/b', b'hello\n', 0)
        run('printf "keep\\n" > $D/k', framed=False)
        check_exact('cp-noclobber', '/bin/cp -n $D/a $D/k && /bin/cat $D/k', b'keep\n', 0)
        check_exact('cp-force', '/bin/cp -f $D/a $D/k && /bin/cat $D/k', b'hello\n', 0)
        check_exact('cp-verbose', '/bin/cp -v $D/a $D/v',
                    b"'/var/lib/shell/c2b2/a' -> '/var/lib/shell/c2b2/v'\n", 0)
        check_exact('cp-same-file', '/bin/cp $D/a $D/a 2>/dev/null', b'', 1)
        check_exact('cp-missing', '/bin/cp $D/nofile $D/z 2>/dev/null', b'', 1)
        check_exact('cp-dir-no-r', '/bin/cp $D/sub $D/sub2 2>/dev/null', b'', 1)
        check_exact('cp-ro-dest', '/bin/cp $D/a /bin/cantwrite 2>/dev/null', b'', 1)

        # Clean up extra files before recursive & multi-source cp to stay well within 8-file / 16-node quota
        run('/bin/rm -rf $D/c $D/k $D/v $D/b', framed=False)
        check_exact('cp-recursive', '/bin/cp -r $D/sub $D/sub2 && /bin/cat $D/sub2/c', b'z\n', 0)
        run('/bin/rm -rf $D/sub2', framed=False)
        check_exact('cp-T', '/bin/cp -T $D/a $D/t1 && /bin/cat $D/t1', b'hello\n', 0)
        check_exact('cp-multi-t', '/bin/cp -t $D/sub $D/a $D/t1 && /bin/ls -1 $D/sub', b'a\nc\nt1\n', 0)

        # Binary copy exact SHA-256 match (within 8 KiB writable-tree file bound)
        run('/bin/rm -rf $D', framed=False)
        run('/bin/mkdir -p $D', framed=False)
        run('/bin/head -c 4096 /boot/c1/binary > $D/src', framed=False)
        exp_sha = hashlib.sha256(boot_files['boot/c1/binary'][:4096]).hexdigest().encode()
        check_exact('cp-binary', '/bin/cp $D/src $D/dst && /bin/sha256sum $D/dst',
                    exp_sha + b'  /var/lib/shell/c2b2/dst\n', 0)
        run('/bin/rm -rf $D', framed=False)

    finally:
        session.kill()

    (args.output / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(f'Coreutils C2b-2a: {len(results)}/{len(results)} checks PASS')


if __name__ == '__main__':
    main()
