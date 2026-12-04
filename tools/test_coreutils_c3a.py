#!/usr/bin/env python3
"""Compare GNU C3a commands against the pinned Linux build in QEMU."""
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

    commands = ['env', 'sleep', 'cut', 'tr', 'uniq', 'tee', 'base64', 'sha256sum']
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

    def check(name, command, data=b'', expected_status=0, digest=False, norm_quote=False):
        cmd_str = ('c2 ' + command + ' | check-pipes digest') if digest else command
        body, status = run(cmd_str)
        if digest:
            assert status == 0 and b'C2_EXIT=' + str(expected_status).encode() in body.splitlines(), (name, body, status)
            assert signature(data) in body.splitlines(), (name, body, data[:200])
        else:
            actual = body.replace(b"'", b"") if norm_quote else body
            assert actual == data and status == expected_status, (name, actual, status, data, expected_status)
        passed.append(name)
        print('PASS ' + name, flush=True)

    def ref_check(name, utility, arguments, command=None, stdin_data=None, digest=False, norm_quote=False):
        result = subprocess.run([str(ref / utility)] + arguments, input=stdin_data,
                                capture_output=True, env=env, timeout=5)
        check(name, command or ('/bin/' + utility + ' ' + shlex.join(arguments)).rstrip(),
              result.stdout, result.returncode, digest=digest, norm_quote=norm_quote)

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

        # env
        ref_check('env-i-kv', 'env', ['-i', 'FOO=bar', 'BAZ=1'])
        check('env-u', 'A=1 /bin/env -u A /bin/printenv A', b'', 1)
        ref_check('env-i-printenv', 'env', ['-i', 'K=V', str(ref / 'printenv')],
                  command='/bin/env -i K=V /bin/printenv')
        ref_check('env-0', 'env', ['-i', 'K=V', '-0'], digest=True)
        check('env-C-pwd', '/bin/env -C /boot/c1 /bin/pwd', b'/boot/c1\n', 0)
        ref_check('env-S', 'env', ['-S', '-i X=9 Y=8'])
        check('env-125', '/bin/env --bad-flag >/dev/null 2>&1', b'', 125)
        check('env-127', '/bin/env /no/such/cmd >/dev/null 2>&1', b'', 127)

        # sleep
        ref_check('sleep-0', 'sleep', ['0'])
        ref_check('sleep-frac', 'sleep', ['0.02'])
        ref_check('sleep-multi', 'sleep', ['0.01', '0.01'])
        ref_check('sleep-suffix', 'sleep', ['0s'])
        ref_check('sleep-sci', 'sleep', ['1e-2'])
        ref_check('sleep-dot', 'sleep', ['.02'])
        check('sleep-neg', '/bin/sleep -1 >/dev/null 2>&1', b'', 1)
        check('sleep-nan', '/bin/sleep nan >/dev/null 2>&1', b'', 1)
        check('sleep-bad-sfx', '/bin/sleep 1x >/dev/null 2>&1', b'', 1)
        check('sleep-missing', '/bin/sleep >/dev/null 2>&1', b'', 1)

        # cut
        ref_check('cut-b', 'cut', ['-b', '1-4', 'rootfs/boot/c1/lines'],
                  command='/bin/cut -b 1-4 /boot/c1/lines')
        ref_check('cut-c', 'cut', ['-c', '2,5-', 'rootfs/boot/c1/lines'],
                  command='/bin/cut -c 2,5- /boot/c1/lines')
        ref_check('cut-f-d-s', 'cut', ['-f', '2', '-d', ':', '-s'],
                  stdin_data=b'a:b:c\nnocolon\nx:y\n',
                  command="printf 'a:b:c\\nnocolon\\nx:y\\n' | /bin/cut -f 2 -d : -s")
        ref_check('cut-complement', 'cut', ['--complement', '-b', '2-3'],
                  stdin_data=b'abcd\n1234\n',
                  command="printf 'abcd\\n1234\\n' | /bin/cut --complement -b 2-3")
        ref_check('cut-z', 'cut', ['-z', '-b', '1-2'],
                  stdin_data=b'abc\0def\0',
                  command="printf 'abc\\0def\\0' | /bin/cut -z -b 1-2", digest=True)
        ref_check('cut-binary', 'cut', ['-b', '1-8', 'rootfs/boot/c1/binary'],
                  command='/bin/cut -b 1-8 /boot/c1/binary', digest=True)

        # tr
        ref_check('tr-upper', 'tr', ['a-z', 'A-Z'], stdin_data=b'Hello Silt 123\n',
                  command="printf 'Hello Silt 123\\n' | /bin/tr a-z A-Z")
        ref_check('tr-d', 'tr', ['-d', '0-9'], stdin_data=b'a1b2c3\n',
                  command="printf 'a1b2c3\\n' | /bin/tr -d 0-9")
        ref_check('tr-s', 'tr', ['-s', ' '], stdin_data=b'a   b  c\n',
                  command="printf 'a   b  c\\n' | /bin/tr -s ' '")
        ref_check('tr-cd', 'tr', ['-cd', 'a-z\n'], stdin_data=b'a1B2c3\n',
                  command="printf 'a1B2c3\\n' | /bin/tr -cd 'a-z\\n'")
        ref_check('tr-class', 'tr', ['[:lower:]', '[:upper:]'], stdin_data=b'abcXYZ\n',
                  command="printf 'abcXYZ\\n' | /bin/tr '[:lower:]' '[:upper:]'")

        # uniq
        ref_check('uniq-def', 'uniq', [], stdin_data=b'aa\naa\nbb\n',
                  command="printf 'aa\\naa\\nbb\\n' | /bin/uniq")
        ref_check('uniq-c', 'uniq', ['-c'], stdin_data=b'aa\naa\nbb\n',
                  command="printf 'aa\\naa\\nbb\\n' | /bin/uniq -c")
        ref_check('uniq-d', 'uniq', ['-d'], stdin_data=b'aa\naa\nbb\n',
                  command="printf 'aa\\naa\\nbb\\n' | /bin/uniq -d")
        ref_check('uniq-u', 'uniq', ['-u'], stdin_data=b'aa\naa\nbb\n',
                  command="printf 'aa\\naa\\nbb\\n' | /bin/uniq -u")
        ref_check('uniq-i', 'uniq', ['-i'], stdin_data=b'AA\naa\nbb\n',
                  command="printf 'AA\\naa\\nbb\\n' | /bin/uniq -i")
        ref_check('uniq-f-s-w', 'uniq', ['-f', '1', '-s', '1', '-w', '2'],
                  stdin_data=b'1 xab\n2 xac\n3 yzz\n',
                  command="printf '1 xab\\n2 xac\\n3 yzz\\n' | /bin/uniq -f 1 -s 1 -w 2")
        check('uniq-file', '/bin/uniq /boot/c1/lines /var/lib/shell/uout && /bin/cat /var/lib/shell/uout',
              subprocess.check_output([str(ref / 'uniq'), 'rootfs/boot/c1/lines'], env=env))
        run('rm -f /var/lib/shell/uout')

        # tee
        check('tee-files',
              "printf 'hello\\n' | /bin/tee /var/lib/shell/t1 /var/lib/shell/t2",
              b'hello\n')
        check('tee-append',
              "printf 'more\\n' | /bin/tee -a /var/lib/shell/t1 >/dev/null && /bin/cat /var/lib/shell/t1",
              b'hello\nmore\n')
        run('rm -f /var/lib/shell/t1 /var/lib/shell/t2')

        # base64
        for fname in ['empty', 'lines', 'binary']:
            ref_check(f'b64-enc-{fname}', 'base64', [f'rootfs/boot/c1/{fname}'],
                      command=f'/bin/base64 /boot/c1/{fname}')
            enc = subprocess.check_output([str(ref / 'base64'), f'rootfs/boot/c1/{fname}'], env=env)
            check(f'b64-dec-{fname}',
                  f'/bin/base64 /boot/c1/{fname} | /bin/base64 -d',
                  Path(f'rootfs/boot/c1/{fname}').read_bytes(),
                  digest=(fname == 'binary'))
        ref_check('b64-w16', 'base64', ['-w', '16', 'rootfs/boot/c1/lines'],
                  command='/bin/base64 -w 16 /boot/c1/lines')
        ref_check('b64-di', 'base64', ['-d', '-i'], stdin_data=b'aGVs!@#\nbG8=\n',
                  command="printf 'aGVs!@#\\nbG8=\\n' | /bin/base64 -d -i")
        check('b64-bad', "printf '!!!' | /bin/base64 -d >/dev/null 2>&1", b'', 1)

        # sha256sum
        for fname in ['empty', 'lines', 'binary']:
            out_ref = subprocess.check_output([str(ref / 'sha256sum'), f'rootfs/boot/c1/{fname}'], env=env)
            expected = out_ref.replace(f'rootfs/boot/c1/{fname}'.encode(), f'/boot/c1/{fname}'.encode())
            check(f'sha-file-{fname}', f'/bin/sha256sum /boot/c1/{fname}', expected)
        ref_check('sha-stdin', 'sha256sum', ['-'], stdin_data=b'abc\n',
                  command="printf 'abc\\n' | /bin/sha256sum -")
        out_tag = subprocess.check_output([str(ref / 'sha256sum'), '--tag', 'rootfs/boot/c1/lines'], env=env)
        check('sha-tag', '/bin/sha256sum --tag /boot/c1/lines',
              out_tag.replace(b'rootfs/boot/c1/lines', b'/boot/c1/lines'))
        run('/bin/sha256sum /boot/c1/lines >/var/lib/shell/sums', framed=False)
        check('sha-c-ok', '/bin/sha256sum -c /var/lib/shell/sums',
              b'/boot/c1/lines: OK\n', norm_quote=True)
        run('rm -f /var/lib/shell/sums')

        # Help/version and multicall dispatch
        for cmd in commands:
            body, status = run(f'/bin/{cmd} --version')
            assert status == 0 and body.startswith(f'{cmd} (GNU coreutils) 9.11\n'.encode()), (cmd, body, status)
            passed.append(f'version-{cmd}')
            body, status = run(f'/bin/coreutils {cmd} --help')
            assert status == 0 and b'Usage:' in body, (cmd, body, status)
            passed.append(f'help-{cmd}')

        complete = True
        print(f'Coreutils C3a: {len(passed)}/{len(passed)} checks PASS', flush=True)
    finally:
        (args.output / 'uart.log').write_bytes(session.output)
        (args.output / 'results.json').write_text(json.dumps({
            'smp': args.smp, 'complete': complete, 'passed': passed,
            'count': len(passed), 'artifacts': hashes,
        }, indent=2) + '\n')
        session.kill()


if __name__ == '__main__':
    main()
