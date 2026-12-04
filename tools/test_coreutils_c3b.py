#!/usr/bin/env python3
"""Compare GNU C3b commands against the pinned Linux build in QEMU."""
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

    commands = ['mktemp', 'comm', 'paste', 'fold', 'expand', 'unexpand', 'join', 'sha512sum']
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

        run('D=/var/lib/shell', framed=False)

        # mktemp
        body, status = run('p=$(/bin/mktemp -p $D t.XXXXXX) && echo "$p" && rm -f "$p"')
        path1 = body.strip()
        assert status == 0 and re.fullmatch(rb'/var/lib/shell/t\.[A-Za-z0-9]{6}', path1), (body, status)
        passed.append('mktemp-file')
        print('PASS mktemp-file', flush=True)

        body, status = run('d=$(/bin/mktemp -d -p $D d.XXXXXX) && echo "$d" && rmdir "$d"')
        dir1 = body.strip()
        assert status == 0 and re.fullmatch(rb'/var/lib/shell/d\.[A-Za-z0-9]{6}', dir1), (body, status)
        passed.append('mktemp-dir')
        print('PASS mktemp-dir', flush=True)

        body, status = run('u=$(/bin/mktemp -u -p $D u.XXXXXX) && test ! -e "$u" && echo "$u"')
        assert status == 0 and re.fullmatch(rb'/var/lib/shell/u\.[A-Za-z0-9]{6}', body.strip()), (body, status)
        passed.append('mktemp-dry-run')
        print('PASS mktemp-dry-run', flush=True)

        body, status = run('s=$(/bin/mktemp --suffix=.txt -p $D s.XXXX) && echo "$s" && rm "$s"')
        assert status == 0 and re.fullmatch(rb'/var/lib/shell/s\.[A-Za-z0-9]{4}\.txt', body.strip()), (body, status)
        passed.append('mktemp-suffix')
        print('PASS mktemp-suffix', flush=True)

        body, status = run('p=$(TMPDIR=$D /bin/mktemp) && echo "$p" && rm -f "$p"')
        assert status == 0 and re.fullmatch(rb'/var/lib/shell/tmp\.[A-Za-z0-9]{10}', body.strip()), (body, status)
        passed.append('mktemp-tmpdir')
        print('PASS mktemp-tmpdir', flush=True)

        body, status = run('a=$(/bin/mktemp -p $D q.XXXX); b=$(/bin/mktemp -p $D q.XXXX); test "$a" != "$b"')
        run('rm -f "$a" "$b"', framed=False)
        assert status == 0, (body, status)
        passed.append('mktemp-unique')
        print('PASS mktemp-unique', flush=True)

        check('mktemp-few-x', '/bin/mktemp -p /var/lib/shell ab.XX >/dev/null 2>&1', b'', 1)
        check('mktemp-bad-sfx', '/bin/mktemp --suffix=a/b -p /var/lib/shell s.XXXX >/dev/null 2>&1', b'', 1)
        check('mktemp-nodir', '/bin/mktemp -p /no/such/dir x.XXXX >/dev/null 2>&1', b'', 1)
        check('mktemp-quiet', '/bin/mktemp -q -p /no/such/dir x.XXXX', b'', 1)

        # comm
        run("printf 'a\\nb\\nc\\n' >/var/lib/shell/a && printf 'b\\nc\\nd\\n' >/var/lib/shell/b", framed=False)
        comm_a = b'a\nb\nc\n'
        comm_b = b'b\nc\nd\n'
        # Use Python temp files for reference comm
        ca_path = args.output / 'comm_a'
        cb_path = args.output / 'comm_b'
        ca_path.write_bytes(comm_a)
        cb_path.write_bytes(comm_b)
        ref_check('comm-def', 'comm', [str(ca_path), str(cb_path)],
                  command='/bin/comm /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-12', 'comm', ['-12', str(ca_path), str(cb_path)],
                  command='/bin/comm -12 /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-23', 'comm', ['-23', str(ca_path), str(cb_path)],
                  command='/bin/comm -23 /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-13', 'comm', ['-13', str(ca_path), str(cb_path)],
                  command='/bin/comm -13 /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-3', 'comm', ['-3', str(ca_path), str(cb_path)],
                  command='/bin/comm -3 /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-total', 'comm', ['--total', str(ca_path), str(cb_path)],
                  command='/bin/comm --total /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-delim', 'comm', ['--output-delimiter=,', str(ca_path), str(cb_path)],
                  command='/bin/comm --output-delimiter=, /var/lib/shell/a /var/lib/shell/b')
        ref_check('comm-stdin', 'comm', ['-12', '-', str(cb_path)], stdin_data=comm_a,
                  command="printf 'a\\nb\\nc\\n' | /bin/comm -12 - /var/lib/shell/b")
        run("printf 'z\\na\\n' >/var/lib/shell/a", framed=False)
        check('comm-unsorted', '/bin/comm --check-order /var/lib/shell/a /var/lib/shell/b >/dev/null 2>&1', b'', 1)
        run('rm -f /var/lib/shell/a /var/lib/shell/b', framed=False)

        # paste
        run("printf '1\\n2\\n' >/var/lib/shell/a && printf 'x\\ny\\nz\\n' >/var/lib/shell/b", framed=False)
        pa_path = args.output / 'paste_a'
        pb_path = args.output / 'paste_b'
        pa_path.write_bytes(b'1\n2\n')
        pb_path.write_bytes(b'x\ny\nz\n')
        ref_check('paste-def', 'paste', [str(pa_path), str(pb_path)],
                  command='/bin/paste /var/lib/shell/a /var/lib/shell/b')
        ref_check('paste-d', 'paste', ['-d', ':', str(pa_path), str(pb_path)],
                  command='/bin/paste -d : /var/lib/shell/a /var/lib/shell/b')
        ref_check('paste-d-rot', 'paste', ['-d', ',:', str(pa_path), str(pb_path), str(pa_path)],
                  command='/bin/paste -d ,: /var/lib/shell/a /var/lib/shell/b /var/lib/shell/a')
        ref_check('paste-s', 'paste', ['-s', '-d', ',', str(pb_path)],
                  command='/bin/paste -s -d , /var/lib/shell/b')
        ref_check('paste-stdin', 'paste', ['-d', ':', '-', str(pb_path)], stdin_data=b'p\nq\n',
                  command="printf 'p\\nq\\n' | /bin/paste -d : - /var/lib/shell/b")
        check('paste-missing', '/bin/paste /no/such/file >/dev/null 2>&1', b'', 1)
        run('rm -f /var/lib/shell/a /var/lib/shell/b', framed=False)

        # fold
        ref_check('fold-w5', 'fold', ['-w', '5'], stdin_data=b'abcdefghij\n1234\n',
                  command="printf 'abcdefghij\\n1234\\n' | /bin/fold -w 5")
        ref_check('fold-s-w8', 'fold', ['-s', '-w', '8'], stdin_data=b'hello world silt\n',
                  command="printf 'hello world silt\\n' | /bin/fold -s -w 8")
        ref_check('fold-b-w4', 'fold', ['-b', '-w', '4'], stdin_data=b'a\tbcdef\n',
                  command="printf 'a\\tbcdef\\n' | /bin/fold -b -w 4")
        ref_check('fold-file', 'fold', ['-w', '20', 'rootfs/boot/c1/lines'],
                  command='/bin/fold -w 20 /boot/c1/lines')
        check('fold-bad-w', '/bin/fold -w 0 >/dev/null 2>&1', b'', 1)

        # expand
        ref_check('expand-def', 'expand', [], stdin_data=b'\ta\tb\n',
                  command="printf '\\ta\\tb\\n' | /bin/expand")
        ref_check('expand-t4', 'expand', ['-t', '4'], stdin_data=b'\tx\t\ty\n',
                  command="printf '\\tx\\t\\ty\\n' | /bin/expand -t 4")
        ref_check('expand-list', 'expand', ['-t', '3,7'], stdin_data=b'\ta\tb\tc\n',
                  command="printf '\\ta\\tb\\tc\\n' | /bin/expand -t 3,7")
        ref_check('expand-i', 'expand', ['-i', '-t', '4'], stdin_data=b'\ta\tb\n',
                  command="printf '\\ta\\tb\\n' | /bin/expand -i -t 4")
        check('expand-bad', '/bin/expand -t 5,2 >/dev/null 2>&1', b'', 1)

        # unexpand
        ref_check('unexpand-def', 'unexpand', [], stdin_data=b'        a        b\n',
                  command="printf '        a        b\\n' | /bin/unexpand")
        ref_check('unexpand-a', 'unexpand', ['-a', '-t', '4'], stdin_data=b'    a   b\n',
                  command="printf '    a   b\\n' | /bin/unexpand -a -t 4")
        ref_check('unexpand-first', 'unexpand', ['--first-only', '-t', '4'], stdin_data=b'    a    b\n',
                  command="printf '    a    b\\n' | /bin/unexpand --first-only -t 4")
        check('expand-unexpand-rt',
              "printf '\\ta\\t\\tb\\n' | /bin/expand -t 4 | /bin/unexpand -a -t 4",
              b'\ta\t\tb\n')

        # join
        run("printf '1 a\\n2 b\\n3 c\\n' >/var/lib/shell/a && printf '1 x\\n2 y\\n4 z\\n' >/var/lib/shell/b",
            framed=False)
        ja_path = args.output / 'join_a'
        jb_path = args.output / 'join_b'
        ja_path.write_bytes(b'1 a\n2 b\n3 c\n')
        jb_path.write_bytes(b'1 x\n2 y\n4 z\n')
        ref_check('join-def', 'join', [str(ja_path), str(jb_path)],
                  command='/bin/join /var/lib/shell/a /var/lib/shell/b')
        ref_check('join-a1', 'join', ['-a', '1', str(ja_path), str(jb_path)],
                  command='/bin/join -a 1 /var/lib/shell/a /var/lib/shell/b')
        ref_check('join-a2', 'join', ['-a', '2', str(ja_path), str(jb_path)],
                  command='/bin/join -a 2 /var/lib/shell/a /var/lib/shell/b')
        ref_check('join-v1', 'join', ['-v', '1', str(ja_path), str(jb_path)],
                  command='/bin/join -v 1 /var/lib/shell/a /var/lib/shell/b')
        ref_check('join-e-o', 'join', ['-a', '1', '-e', 'NA', '-o', '0,1.2,2.2', str(ja_path), str(jb_path)],
                  command='/bin/join -a 1 -e NA -o 0,1.2,2.2 /var/lib/shell/a /var/lib/shell/b')
        ref_check('join-t-fields', 'join', ['-t', ':', '-1', '2', '-2', '1', '-', str(jb_path)],
                  stdin_data=b'left:1\n',
                  command="printf 'left:1\\n' | /bin/join -t : -1 2 -2 1 - /var/lib/shell/b")
        run("printf 'k v1\\n' >/var/lib/shell/a && printf 'K v2\\n' >/var/lib/shell/b", framed=False)
        jia = args.output / 'join_ia'
        jib = args.output / 'join_ib'
        jia.write_bytes(b'k v1\n')
        jib.write_bytes(b'K v2\n')
        ref_check('join-icase', 'join', ['-i', str(jia), str(jib)],
                  command='/bin/join -i /var/lib/shell/a /var/lib/shell/b')
        run("printf '1 x\\n2 y\\n4 z\\n' >/var/lib/shell/b", framed=False)
        res_hdr = subprocess.run([str(ref / 'join'), '--header', '-', str(jb_path)],
                                 input=b'1 a\n2 b\n', capture_output=True, env=env, timeout=5)
        check('join-header', "printf '1 a\\n2 b\\n' | /bin/join --header - /var/lib/shell/b",
              res_hdr.stdout, res_hdr.returncode)
        check('join-missing', '/bin/join /no/such/a /no/such/b >/dev/null 2>&1', b'', 1)
        run('rm -f /var/lib/shell/a /var/lib/shell/b', framed=False)

        # sha512sum
        for fname in ['empty', 'lines', 'binary']:
            out_ref = subprocess.check_output([str(ref / 'sha512sum'), f'rootfs/boot/c1/{fname}'], env=env)
            expected = out_ref.replace(f'rootfs/boot/c1/{fname}'.encode(), f'/boot/c1/{fname}'.encode())
            check(f'sha512-file-{fname}', f'/bin/sha512sum /boot/c1/{fname}', expected)
        ref_check('sha512-stdin', 'sha512sum', ['-'], stdin_data=b'abc\n',
                  command="printf 'abc\\n' | /bin/sha512sum -")
        out_tag = subprocess.check_output([str(ref / 'sha512sum'), '--tag', 'rootfs/boot/c1/lines'], env=env)
        check('sha512-tag', '/bin/sha512sum --tag /boot/c1/lines',
              out_tag.replace(b'rootfs/boot/c1/lines', b'/boot/c1/lines'))
        run('/bin/sha512sum /boot/c1/lines >/var/lib/shell/sums', framed=False)
        check('sha512-c-ok', '/bin/sha512sum -c /var/lib/shell/sums',
              b'/boot/c1/lines: OK\n', norm_quote=True)
        run('printf "%0128d  /boot/c1/lines\\n" 0 >/var/lib/shell/sums', framed=False)
        check('sha512-c-fail', '/bin/sha512sum -c /var/lib/shell/sums >/dev/null 2>&1', b'', 1)
        check('sha512-missing', '/bin/sha512sum /no/such/file >/dev/null 2>&1', b'', 1)
        run('rm -f /var/lib/shell/sums', framed=False)

        # Help/version and multicall dispatch
        for cmd in commands:
            body, status = run(f'/bin/{cmd} --version')
            assert status == 0 and body.startswith(f'{cmd} (GNU coreutils) 9.11\n'.encode()), (cmd, body, status)
            passed.append(f'version-{cmd}')
            body, status = run(f'/bin/coreutils {cmd} --help')
            assert status == 0 and b'Usage:' in body, (cmd, body, status)
            passed.append(f'help-{cmd}')

        complete = True
        print(f'Coreutils C3b: {len(passed)}/{len(passed)} checks PASS', flush=True)
    finally:
        (args.output / 'uart.log').write_bytes(session.output)
        (args.output / 'results.json').write_text(json.dumps({
            'smp': args.smp, 'complete': complete, 'passed': passed,
            'count': len(passed), 'artifacts': hashes,
        }, indent=2) + '\n')
        session.kill()


if __name__ == '__main__':
    main()
