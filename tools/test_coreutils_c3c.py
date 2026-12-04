#!/usr/bin/env python3
"""Compare GNU C3c commands against the pinned Linux build in QEMU."""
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


def signature(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return f'{len(data)}:{value:x}'.encode()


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

    commands = ['printf', 'seq', 'date', 'sort']
    image = Image(args.rootfs)
    inode = image.lookup('/bin/coreutils')
    for name in commands:
        assert image.lookup('/bin/' + name) == inode

    env = dict(os.environ, LC_ALL='C')
    env.pop('POSIXLY_CORRECT', None)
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
        text = command + ("; r=$?; printf '\\nC3_STATUS=%s\\n' \"$r\"" if framed else '')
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
        match = re.search(rb'\nC3_STATUS=(\d+)\n', body)
        assert match, body
        return body[:match.start()], int(match[1])

    def check(name, command, data=b'', expected_status=0, digest=False):
        cmd_str = ('c2 ' + command + ' | check-pipes digest') if digest else command
        body, status = run(cmd_str)
        if digest:
            assert status == 0 and b'C2_EXIT=' + str(expected_status).encode() in body.splitlines(), (name, body, status)
            assert signature(data) in body.splitlines(), (name, body, data[:200])
        else:
            assert body == data and status == expected_status, (name, body, status, data, expected_status)
        passed.append(name)
        print('PASS ' + name, flush=True)

    def ref_check(name, utility, arguments, command=None, stdin_data=None, digest=False, extra_env=None):
        run_env = dict(env, **extra_env) if extra_env else env
        result = subprocess.run([str(ref / utility)] + arguments, input=stdin_data,
                                capture_output=True, env=run_env, timeout=5)
        check(name, command or ('/bin/' + utility + ' ' + shlex.join(arguments)).rstrip(),
              result.stdout, result.returncode, digest=digest)

    try:
        session.start()
        if args.kernel is not None:
            if not session.read_until(SESSION_PROMPT, timeout=120):
                raise TimeoutError('Silt silt-ram startup failed: ' + repr(session.output[-2500:]))
            assert b'SILT_SESSION_READY: sh startup complete' in session.output
            assert b'SILT_WRITABLE_TREE: ready' in session.output
        else:
            await_session(session)
        run('c2() { "$@" 2>/dev/null; echo C2_EXIT=$? >&2; }', framed=False)

        # printf
        ref_check('printf-int-hex', 'printf', ['%05d %x %X %o %u\\n', '42', '255', '255', '8', '99'])
        ref_check('printf-str-chr', 'printf', ['%-6s %c %s\\n', 'hi', 'Z', 'silt'])
        ref_check('printf-float', 'printf', ['%.2f %e %g %F\\n', '3.14159', '1234.5', '0.0001', '2.5'])
        check('printf-hexfloat', '/bin/printf "%a\\n" 1.5', b'0x1.8p+0\n')
        ref_check('printf-star', 'printf', ['%*.*f\\n', '7', '2', '3.5'])
        ref_check('printf-esc', 'printf', ['\\x41\\102\\t\\n'])
        ref_check('printf-b', 'printf', ['%b\\n', 'a\\tb\\n'])
        ref_check('printf-q', 'printf', ['%q\\n', 'a b'])
        ref_check('printf-reuse', 'printf', ['[%s]', 'x', 'y', 'z'])
        ref_check('printf-uni', 'printf', ['\\u0041\\n'])
        check('printf-bad-num', '/bin/printf "%d\\n" notnum 2>/dev/null', b'0\n', 1)

        # seq
        ref_check('seq-5', 'seq', ['5'])
        ref_check('seq-range', 'seq', ['2', '5'])
        ref_check('seq-step', 'seq', ['1', '2', '9'])
        ref_check('seq-neg', 'seq', ['5', '-1', '1'])
        ref_check('seq-w', 'seq', ['-w', '8', '10'])
        ref_check('seq-s', 'seq', ['-s', ',', '1', '4'])
        ref_check('seq-frac', 'seq', ['0', '0.25', '1'])
        ref_check('seq-small', 'seq', ['0', '0.000001', '0.000003'])
        ref_check('seq-fmt', 'seq', ['-f', 'item-%02g', '1', '3'])
        check('seq-bad', '/bin/seq nope >/dev/null 2>&1', b'', 1)

        # date
        ref_check('date-epoch', 'date', ['-u', '-d', '@0', '+%F %T %Z'])
        ref_check('date-fmt', 'date', ['-u', '-d', '@1700000000', '+%Y-%m-%d %H:%M:%S %u %j'])
        ref_check('date-leap', 'date', ['-u', '-d', '2024-02-28 + 1 day', '+%F'])
        ref_check('date-sec', 'date', ['-u', '-d', '2026-04-15 12:34:56', '+%s'])
        ref_check('date-tz', 'date', ['-d', '@0', '+%F %T %z'],
                  command="TZ=UTC-3 /bin/date -d '@0' '+%F %T %z'",
                  extra_env={'TZ': 'UTC-3'})
        ref_check('date-iso', 'date', ['-u', '-d', '@1700000000', '-I'])
        ref_check('date-rfc', 'date', ['-u', '-d', '@1700000000', '-R'])
        body, status = run('/bin/date -u +%s')
        assert status == 0 and body.strip().isdigit(), (body, status)
        passed.append('date-live')
        print('PASS date-live', flush=True)
        check('date-set-eperm', "/bin/date -s '@0' >/dev/null 2>&1", b'', 1)
        check('date-bad', "/bin/date -d 'not-a-date' >/dev/null 2>&1", b'', 1)

        # sort
        ref_check('sort-lex', 'sort', [], stdin_data=b'b\na\nc\n',
                  command="printf 'b\\na\\nc\\n' | /bin/sort")
        ref_check('sort-r', 'sort', ['-r'], stdin_data=b'a\nc\nb\n',
                  command="printf 'a\\nc\\nb\\n' | /bin/sort -r")
        ref_check('sort-n', 'sort', ['-n'], stdin_data=b'10\n-2\n2.5\n1\n',
                  command="printf '10\\n-2\\n2.5\\n1\\n' | /bin/sort -n")
        ref_check('sort-g', 'sort', ['-g'], stdin_data=b'1e2\n20\n3.5\n',
                  command="printf '1e2\\n20\\n3.5\\n' | /bin/sort -g")
        ref_check('sort-V', 'sort', ['-V'], stdin_data=b'v1.10\nv1.2\nv1.1\n',
                  command="printf 'v1.10\\nv1.2\\nv1.1\\n' | /bin/sort -V")
        ref_check('sort-M', 'sort', ['-M'], stdin_data=b'Dec\nJan\nFeb\n',
                  command="printf 'Dec\\nJan\\nFeb\\n' | /bin/sort -M")
        ref_check('sort-h', 'sort', ['-h'], stdin_data=b'1M\n2K\n500\n',
                  command="printf '1M\\n2K\\n500\\n' | /bin/sort -h")
        ref_check('sort-u', 'sort', ['-u'], stdin_data=b'b\na\nb\na\n',
                  command="printf 'b\\na\\nb\\na\\n' | /bin/sort -u")
        ref_check('sort-f', 'sort', ['-f'], stdin_data=b'b\nA\nc\n',
                  command="printf 'b\\nA\\nc\\n' | /bin/sort -f")
        ref_check('sort-kt', 'sort', ['-t', ':', '-k', '2,2n'], stdin_data=b'x:10\ny:2\nz:3\n',
                  command="printf 'x:10\\ny:2\\nz:3\\n' | /bin/sort -t : -k 2,2n")
        check('sort-c-ok', "printf 'a\\nb\\n' | /bin/sort -c", b'', 0)
        check('sort-c-bad', "printf 'b\\na\\n' | /bin/sort -c >/dev/null 2>&1", b'', 1)
        check('sort-o', "printf 'b\\na\\n' | /bin/sort -o /var/lib/shell/sout && /bin/cat /var/lib/shell/sout",
              b'a\nb\n')
        run('rm -f /var/lib/shell/sout', framed=False)
        check('sort-R', "printf 'a\\nb\\nc\\n' | /bin/sort -R | /bin/sort", b'a\nb\nc\n')
        ref_check('sort-par', 'sort', ['--parallel=2'], stdin_data=b'c\na\nb\n',
                  command="printf 'c\\na\\nb\\n' | /bin/sort --parallel=2")
        check('sort-missing', '/bin/sort /no/such/file >/dev/null 2>&1', b'', 2)

        # Help/version and multicall dispatch
        for cmd in commands:
            body, status = run(f'/bin/{cmd} --version')
            assert status == 0 and body.startswith(f'{cmd} (GNU coreutils) 9.11\n'.encode()), (cmd, body, status)
            passed.append(f'version-{cmd}')
            body, status = run(f'/bin/coreutils {cmd} --help')
            assert status == 0 and b'Usage:' in body, (cmd, body, status)
            passed.append(f'help-{cmd}')

        complete = True
        print(f'Coreutils C3c: {len(passed)}/{len(passed)} checks PASS', flush=True)
    finally:
        (args.output / 'uart.log').write_bytes(session.output)
        (args.output / 'results.json').write_text(json.dumps({
            'smp': args.smp, 'complete': complete, 'passed': passed,
            'count': len(passed), 'artifacts': hashes,
        }, indent=2) + '\n')
        session.kill()


if __name__ == '__main__':
    main()
