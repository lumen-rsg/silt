#!/usr/bin/env python3
"""Verify GNU C2b-2b mv, chmod, and stat against Linux reference in QEMU."""
import argparse
import json
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import time
from release_boot import await_session, SESSION_PROMPT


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
                line = f"{command}; r=$?; printf '\\nC2B2B_STATUS=%s\\n' \"$r\""
            else:
                line = command
            assert len(line.encode()) <= 126, f'command too long ({len(line)}): {line}'
            start = len(session.output)
            session.send(line)
            if framed:
                assert session.read_until(b'C2B2B_STATUS=', 60, start), f'missing status for {command}'
                assert session.read_until(SESSION_PROMPT, 60, start), f'missing prompt for {command}'
                chunk = bytes(session.output[start:])
                m = re.search(rb'\nC2B2B_STATUS=(\d+)\r?\n', chunk)
                assert m, f'bad status line for {command}: {chunk!r}'
                status = int(m.group(1))
                after_cmd = chunk.split(b'\n', 1)[1] if b'\n' in chunk else chunk
                body = bytearray(after_cmd[:m.start() - (len(chunk) - len(after_cmd))].replace(b'\r\n', b'\n'))
                return bytes(body), status
            else:
                assert session.read_until(SESSION_PROMPT, 60, start), f'missing prompt for {command}'
                return b'', 0

        def check_exact(name: str, command: str, expected: bytes, expected_status: int = 0):
            body, status = run(command)
            assert body == expected and status == expected_status, (name, body, status, expected, expected_status)
            results.append({'name': name, 'status': status, 'ok': True})
            print(f'PASS {name}', flush=True)

        def ref_check(name: str, utility: str, arguments: list[str], command: str, expected_status: int = 0):
            res = subprocess.run([str(args.reference / utility), *arguments],
                                 capture_output=True, env=env, check=False)
            assert res.returncode == expected_status, (name, res.returncode, res.stderr)
            check_exact(name, command, res.stdout, expected_status=expected_status)

        run('D=/var/lib/shell/c2b2b', framed=False)
        run('/bin/rm -rf $D && /bin/mkdir -p $D/sub', framed=False)
        run('printf "hello\\n" > $D/a && printf "world\\n" > $D/b', framed=False)

        # stat tests
        check_exact('stat-c-file', '/bin/stat -c "%a %F %U %G %s" $D/a',
                    b'644 regular file root root 6\n', 0)
        check_exact('stat-c-dir', '/bin/stat -c "%a %F" $D/sub',
                    b'755 directory\n', 0)
        check_exact('stat-printf', '/bin/stat --printf "%n:%s\\n" $D/a',
                    b'/var/lib/shell/c2b2b/a:6\n', 0)
        check_exact('stat-terse-ok', '/bin/stat -t $D/a >/dev/null', b'', 0)
        ref_check('stat-ref-lines', 'stat', ['-c', '%s %F', 'rootfs/boot/c1/lines'],
                  '/bin/stat -c "%s %F" /boot/c1/lines')
        check_exact('stat-fs-enosys', '/bin/stat -f $D/a 2>/dev/null', b'', 1)
        check_exact('stat-missing', '/bin/stat $D/missing 2>/dev/null', b'', 1)

        # chmod tests
        check_exact('chmod-octal-file', '/bin/chmod 0600 $D/a && /bin/stat -c %a $D/a', b'600\n', 0)
        check_exact('chmod-sym-file', '/bin/chmod u+x,go-rwx $D/a && /bin/stat -c %a $D/a', b'700\n', 0)
        check_exact('chmod-a-r', '/bin/chmod a=r $D/a && /bin/stat -c %a $D/a', b'444\n', 0)
        check_exact('chmod-dir', '/bin/chmod 0700 $D/sub && /bin/stat -c "%a %A" $D/sub',
                    b'700 drwx------\n', 0)
        check_exact('chmod-ref', '/bin/chmod --reference=$D/b $D/a && /bin/stat -c %a $D/a', b'644\n', 0)
        check_exact('chmod-c', '/bin/chmod -c 0640 $D/a | /bin/wc -l', b'1\n', 0)
        check_exact('chmod-v', '/bin/chmod -v 0640 $D/a | /bin/wc -l', b'1\n', 0)
        check_exact('chmod-R', '/bin/chmod -R 0755 $D && /bin/stat -c %a $D/a', b'755\n', 0)
        check_exact('chmod-cp-p', '/bin/chmod 0600 $D/a && /bin/cp --preserve=mode $D/a $D/p && /bin/stat -c %a $D/p',
                    b'600\n', 0)
        check_exact('chmod-ro', '/bin/chmod 0644 /bin/cat 2>/dev/null', b'', 1)
        check_exact('chmod-missing', '/bin/chmod 0644 $D/missing 2>/dev/null', b'', 1)

        # mv tests
        run('/bin/rm -rf $D/p', framed=False)
        body_ino, st_ino = run('/bin/stat -c %i $D/a')
        assert st_ino == 0
        ino_a = body_ino.strip()
        check_exact('mv-same-dir', '/bin/mv $D/a $D/a2 && /bin/stat -c %i $D/a2', ino_a + b'\n', 0)
        check_exact('mv-cross-dir', '/bin/mv $D/a2 $D/sub/a3 && /bin/stat -c %i $D/sub/a3',
                    ino_a + b'\n', 0)
        check_exact('mv-overwrite', '/bin/mv $D/b $D/sub/a3 && /bin/cat $D/sub/a3', b'world\n', 0)
        check_exact('mv-dir-rename', '/bin/mv $D/sub $D/sub2 && /bin/cat $D/sub2/a3', b'world\n', 0)
        run('/bin/mkdir -p $D/d1 $D/d2', framed=False)
        check_exact('mv-dir-cross', '/bin/mv $D/sub2 $D/d1/sub3 && /bin/cat $D/d1/sub3/a3',
                    b'world\n', 0)
        check_exact('mv-v', '/bin/mv -v $D/d1/sub3/a3 $D/v1',
                    b"renamed '/var/lib/shell/c2b2b/d1/sub3/a3' -> '/var/lib/shell/c2b2b/v1'\n", 0)
        run('printf "keep\\n" > $D/k', framed=False)
        check_exact('mv-n', '/bin/mv -n $D/v1 $D/k && /bin/cat $D/k', b'keep\n', 0)
        check_exact('mv-f', '/bin/mv -f $D/v1 $D/k && /bin/cat $D/k', b'world\n', 0)
        check_exact('mv-t', '/bin/mv -t $D/d2 $D/k && /bin/cat $D/d2/k', b'world\n', 0)

        # mv error cases
        check_exact('mv-missing', '/bin/mv $D/none $D/x 2>/dev/null', b'', 1)
        check_exact('mv-self-sub', '/bin/mv $D/d1 $D/d1/sub3/self 2>/dev/null', b'', 1)
        check_exact('mv-dir-onto-file', '/bin/mv $D/d1 $D/d2/k 2>/dev/null', b'', 1)
        check_exact('mv-file-onto-dir', '/bin/mv -T $D/d2/k $D/d1 2>/dev/null', b'', 1)
        check_exact('mv-nonempty-dir', '/bin/mv -T $D/d1 $D/d2 2>/dev/null', b'', 1)
        check_exact('mv-ro-dest', '/bin/mv $D/d2/k /bin/cantmove 2>/dev/null', b'', 1)

        # mv cross-volume EXDEV fallback (/tmp -> /var/lib/shell)
        run('/bin/rm -rf $D/d1 $D/d2', framed=False)
        run('printf "xdev\\n" > /tmp/mv_xdev', framed=False)
        check_exact('mv-xdev', '/bin/mv /tmp/mv_xdev $D/xdev 2>/dev/null && /bin/cat $D/xdev', b'xdev\n', 0)
        check_exact('mv-xdev-unlinked', 'test ! -e /tmp/mv_xdev', b'', 0)
        run('/bin/rm -rf $D', framed=False)

    finally:
        session.kill()

    (args.output / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(f'Coreutils C2b-2b: {len(results)}/{len(results)} checks PASS')


if __name__ == '__main__':
    main()
