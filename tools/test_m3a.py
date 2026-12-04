#!/usr/bin/env python3
"""Verify M3a CSPRNG, VirtIO-RNG, /dev/{urandom,zero}, poll/select, and getpass in QEMU."""
import argparse
from pathlib import Path
import re
import select
import subprocess
import sys
import time
from release_boot import await_session, SESSION_PROMPT


class RamQemuSession:
    def __init__(self, neva_tools: Path, kernel: Path, smp: int, log_path: Path,
                 with_rng: bool):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-nographic', '-kernel', str(kernel),
        ]
        if with_rng:
            cmd += ['-device', 'virtio-rng-device']
        self._prepared_ctx = prepared_qemu_command(cmd, kernel)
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


def run_cmd(session, cmd: str, marker: str, timeout: float = 30) -> str:
    start = len(session.output)
    session.send(cmd + '; echo ' + marker + ':$?')
    if not session.read_until(SESSION_PROMPT, timeout=timeout, start_offset=start):
        raise TimeoutError(f'timeout running {cmd!r}: {session.output[start:].decode(errors="replace")}')
    text = session.output[start:].decode('utf-8', errors='replace').replace('\r\n', '\n')
    m = re.search(rf'{re.escape(marker)}:(\d+)', text)
    if not m or int(m.group(1)) != 0:
        raise AssertionError(f'command {cmd!r} failed: {text!r}')
    return text


def run_suite(neva_tools: Path, kernel: Path, smp: int, out_dir: Path, with_rng: bool):
    out_dir.mkdir(parents=True, exist_ok=True)
    session = RamQemuSession(neva_tools, kernel, smp, out_dir / 'uart.log', with_rng)
    session.start()
    try:
        if not session.read_until(b'SILT_SESSION_READY: sh startup complete', timeout=90):
            raise TimeoutError('session never became ready')
        if not session.read_until(SESSION_PROMPT, timeout=30):
            raise TimeoutError('shell prompt never appeared')
        out = run_cmd(session, '/bin/check-m3a all', 'M3A_DONE', timeout=45)
        expected_hw = f'hw_rng={1 if with_rng else 0}'
        for needle in ('csprng: ready=1 ' + expected_hw,
                       'M3A_CSPRNG: PASS',
                       'M3A_POLL_PIPE: PASS',
                       'M3A_POLL_MULTI: PASS',
                       'M3A_POLL_PTY: PASS',
                       'M3A_GETPASS: PASS',
                       'M3A_ALL: PASS'):
            if needle not in out:
                raise AssertionError(f'missing {needle!r} in:\n{out}')

        # Shell pipeline checks on /dev/urandom and /dev/zero
        z = run_cmd(session, '/bin/head -c 16 /dev/zero | /bin/wc -c', 'M3A_Z')
        if '\n16\n' not in z:
            raise AssertionError(f'unexpected /dev/zero wc output: {z!r}')

        u1 = run_cmd(session, '/bin/head -c 32 /dev/urandom | /bin/sha256sum', 'M3A_U1')
        u2 = run_cmd(session, '/bin/head -c 32 /dev/urandom | /bin/sha256sum', 'M3A_U2')
        h1 = re.search(r'([0-9a-f]{64})', u1)
        h2 = re.search(r'([0-9a-f]{64})', u2)
        if not h1 or not h2 or h1.group(1) == h2.group(1):
            raise AssertionError(f'unexpected /dev/urandom sha256sum: {u1!r} vs {u2!r}')
    finally:
        session.kill()
    print(f'M3A QEMU PASS (smp={smp}, virtio_rng={with_rng})')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, default=Path('../neva-microkernel'))
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--skip-no-rng', action='store_true')
    args = parser.parse_args()

    neva_tools = args.neva_source / 'tools'
    kernel = args.kernel.resolve()
    run_suite(neva_tools, kernel, args.smp, args.output / f'smp{args.smp}-rng', True)
    if not args.skip_no_rng:
        run_suite(neva_tools, kernel, args.smp, args.output / f'smp{args.smp}-norng', False)


if __name__ == '__main__':
    main()
