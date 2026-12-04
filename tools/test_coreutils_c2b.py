#!/usr/bin/env python3
"""Verify GNU C2b-1 filesystem commands against Linux reference in QEMU."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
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

    commands = ['mkdir', 'rmdir', 'touch', 'sync', 'rm']
    image = Image(args.rootfs)
    inode = image.lookup('/bin/coreutils')
    for name in commands:
        assert image.lookup('/bin/' + name) == inode

    ref = args.reference.resolve()
    for name in commands:
        assert subprocess.check_output([str(ref / name), '--version']).startswith(
            f'{name} (GNU coreutils) 9.11\n'.encode())

    if args.kernel is not None:
        kernel = args.kernel.resolve()
        session = RamQemuSession(args.neva_source.resolve() / 'tools', kernel,
                                 args.smp, args.output / 'uart.log')
        hashes = {str(args.rootfs): hashlib.sha256(args.rootfs.read_bytes()).hexdigest(),
                  str(kernel): hashlib.sha256(kernel.read_bytes()).hexdigest()}
    else:
        sys.path.insert(0, str(args.neva_source.resolve() / 'tools'))
        sys.argv = ['test_runner.py', str(args.neva_build.resolve()), '--skip-build',
                    f'--smp={args.smp}', '--nevfs-image=' + str(args.rootfs.resolve())]
        import test_runner as runner
        session = runner.QemuSession()
        hashes = {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in
                  [args.rootfs, args.neva_build / 'neva.elf',
                   args.neva_build / 'disk.img', args.neva_build / 'ext4.img']}
        hashes.update({str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                       for p in (args.neva_build / 'apps').glob('*.elf')})
    passed = []
    complete = False
    hashes.update({str(ref / name): hashlib.sha256((ref / name).read_bytes()).hexdigest()
                   for name in commands})

    def run(command, framed=True):
        text = command + ("; r=$?; printf '\\nC2B_STATUS=%s\\n' \"$r\"" if framed else '')
        if len(text.encode()) > 126 or '\n' in text:
            raise ValueError('terminal frame too long: ' + text)
        start = len(session.output)
        session.send(text)
        if not session.read_until(text.encode(), timeout=20, start_offset=start):
            raise TimeoutError('command echo')
        after = session.output.index(text.encode(), start) + len(text.encode())
        if not session.read_until(SESSION_PROMPT, timeout=60, start_offset=after):
            raise TimeoutError(command)
        body = session.output[after:].replace(b'\r\n', b'\n')
        assert body.startswith(b'\n'), body
        body = body[1:]
        if not framed:
            return body, 0
        match = re.search(rb'\nC2B_STATUS=(\d+)\n', body)
        assert match, body
        return body[:match.start()], int(match[1])

    def check(name, command, data=b'', expected_status=0):
        body, status = run(command)
        assert body == data and status == expected_status, (name, body, status, data, expected_status)
        passed.append(name)
        print('PASS ' + name, flush=True)

    try:
        session.start()
        if args.kernel is not None:
            if not session.read_until(SESSION_PROMPT, timeout=120):
                raise TimeoutError('Silt silt-ram startup failed: ' + repr(session.output[-2500:]))
            assert b'SILT_SESSION_READY: sh startup complete' in session.output
            assert b'SILT_WRITABLE_TREE: ready' in session.output
        else:
            await_session(session)
        run('D=/var/lib/shell', framed=False)

        # mkdir
        check('mkdir-basic', '/bin/mkdir $D/d1 && test -d $D/d1', b'', 0)
        check('mkdir-exists', '/bin/mkdir $D/d1 2>/dev/null', b'', 1)
        check('mkdir-p', '/bin/mkdir -p $D/a/b/c && test -d $D/a/b/c', b'', 0)
        check('mkdir-p-idem', '/bin/mkdir -p $D/a/b/c', b'', 0)
        check('mkdir-v', '/bin/mkdir -v $D/dv', b"mkdir: created directory '/var/lib/shell/dv'\n", 0)
        check('mkdir-mode', '/bin/mkdir -m 0700 $D/dm && test -d $D/dm', b'', 0)
        check('mkdir-ro', '/bin/mkdir /bin/nope 2>/dev/null', b'', 1)

        # rmdir
        check('rmdir-empty', '/bin/rmdir $D/d1 $D/dv $D/dm && test ! -e $D/d1', b'', 0)
        check('rmdir-nonempty', '/bin/rmdir $D/a 2>/dev/null', b'', 1)
        check('rmdir-ignore-nonempty', '/bin/rmdir --ignore-fail-on-non-empty $D/a', b'', 0)
        check('rmdir-p', 'cd $D && /bin/rmdir -p a/b/c && cd / && test ! -e $D/a', b'', 0)
        check('rmdir-missing', '/bin/rmdir $D/missing 2>/dev/null', b'', 1)

        # touch
        check('touch-create', '/bin/touch $D/t1 $D/t2 && test -f $D/t1 && test -f $D/t2', b'', 0)
        run("echo DATA > $D/t1", framed=False)
        check('touch-preserve', '/bin/touch $D/t1 && /bin/cat $D/t1', b'DATA\n', 0)
        check('touch-c-absent', '/bin/touch -c $D/absent && test ! -e $D/absent', b'', 0)
        check('touch-c-exist', '/bin/touch -c $D/t1', b'', 0)
        check('touch-ro', '/bin/touch /bin/nope 2>/dev/null', b'', 1)
        check('touch-date-enosys', "/bin/touch -d '@0' $D/t1 2>/dev/null", b'', 1)
        check('rmdir-file-err', '/bin/rmdir $D/t1 2>/dev/null', b'', 1)

        # sync
        check('sync-all', '/bin/sync', b'', 0)
        check('sync-file', '/bin/sync $D/t1 $D/t2', b'', 0)
        check('sync-data', '/bin/sync -d $D/t1', b'', 0)
        check('sync-missing', '/bin/sync $D/missing 2>/dev/null', b'', 1)

        # rm
        check('rm-file', '/bin/rm $D/t1 && test ! -e $D/t1', b'', 0)
        check('rm-missing', '/bin/rm $D/t1 2>/dev/null', b'', 1)
        check('rm-f-missing', '/bin/rm -f $D/t1', b'', 0)
        check('rm-v', '/bin/rm -v $D/t2', b"removed '/var/lib/shell/t2'\n", 0)
        check('rm-dir-denied', '/bin/mkdir $D/rd && /bin/rm $D/rd 2>/dev/null', b'', 1)
        check('rm-d-empty', '/bin/rm -d $D/rd && test ! -e $D/rd', b'', 0)
        run('/bin/mkdir -p $D/r/x && /bin/touch $D/r/f $D/r/x/g', framed=False)
        check('rm-recursive', '/bin/rm -rf $D/r && test ! -e $D/r', b'', 0)
        check('rm-preserve-root', '/bin/rm -rf / 2>/dev/null', b'', 1)
        check('rm-ro', '/bin/rm -f /bin/cat 2>/dev/null', b'', 1)

        # Help/version and multicall dispatch
        for cmd in commands:
            body, status = run(f'/bin/{cmd} --version')
            assert status == 0 and body.startswith(f'{cmd} (GNU coreutils) 9.11\n'.encode()), (cmd, body, status)
            passed.append(f'version-{cmd}')
            body, status = run(f'/bin/coreutils {cmd} --help')
            assert status == 0 and b'Usage:' in body, (cmd, body, status)
            passed.append(f'help-{cmd}')

        complete = True
        print(f'Coreutils C2b-1: {len(passed)}/{len(passed)} checks PASS', flush=True)
    finally:
        (args.output / 'uart.log').write_bytes(session.output)
        (args.output / 'results.json').write_text(json.dumps({
            'smp': args.smp, 'complete': complete, 'passed': passed,
            'count': len(passed), 'artifacts': hashes,
        }, indent=2) + '\n')
        session.kill()


if __name__ == '__main__':
    main()
