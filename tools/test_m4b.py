#!/usr/bin/env python3
"""Verify M4b static freestanding LibreSSL 4.4.1 libcrypto in QEMU."""
import argparse
from pathlib import Path
import re
import select
import subprocess
import sys
import time
from release_boot import SESSION_PROMPT
from test_d5_image import Image


class RamQemuSession:
    def __init__(self, neva_tools: Path, kernel: Path, smp: int, log_path: Path):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-nographic', '-kernel', str(kernel),
            '-device', 'virtio-rng-device',
        ]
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


def run_cmd(session, cmd: str, marker: str, timeout: float = 120) -> str:
    start = len(session.output)
    session.send(cmd + '; echo ' + marker + ':$?')
    if not session.read_until(SESSION_PROMPT, timeout=timeout, start_offset=start):
        raise TimeoutError(f'timeout running {cmd!r}: {session.output[start:].decode(errors="replace")}')
    text = session.output[start:].decode('utf-8', errors='replace').replace('\r\n', '\n')
    m = re.search(rf'{re.escape(marker)}:(\d+)', text)
    if not m or int(m.group(1)) != 0:
        raise AssertionError(f'command {cmd!r} failed: {text!r}')
    return text


def run_suite(neva_tools: Path, kernel: Path, smp: int, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    session = RamQemuSession(neva_tools, kernel, smp, out_dir / 'uart.log')
    session.start()
    try:
        if not session.read_until(b'SILT_SESSION_READY: sh startup complete', timeout=90):
            raise TimeoutError('session never became ready')
        if not session.read_until(SESSION_PROMPT, timeout=30):
            raise TimeoutError('shell prompt never appeared')

        out = run_cmd(session, '/bin/check-m4b all', 'M4B_DONE', timeout=120)
        for needle in (
            'M4B_VERSION: PASS (LibreSSL 4.4.1)',
            'M4B_RAND: PASS',
            'M4B_DIGEST_HMAC: PASS',
            'M4B_CIPHER: PASS',
            'M4B_CURVE25519: PASS',
            'M4B_ECDSA_ECDH: PASS',
            'M4B_RSA_BN: PASS',
            'M4B_ALL: PASS',
        ):
            if needle not in out:
                raise AssertionError(f'missing {needle!r} in:\n{out}')
    finally:
        session.kill()

    root = Path(__file__).resolve().parent.parent
    rootfs = root / 'build/silt-rootfs.img'
    lic_rel = 'usr/share/licenses/libressl/COPYING'
    image = Image(str(rootfs))
    assert image.contents(image.lookup('/' + lic_rel)) == (root / 'rootfs' / lic_rel).read_bytes()
    print(f'M4B QEMU PASS (smp={smp})')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, default=Path('../neva-microkernel'))
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    run_suite(args.neva_source / 'tools', args.kernel, args.smp, args.output)


if __name__ == '__main__':
    main()
