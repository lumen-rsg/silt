#!/usr/bin/env python3
"""Verify M5a OpenSSH 10.6p2 ssh-keygen in QEMU and cross-verify against host OpenSSH."""
import argparse
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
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


def extract_block(text: str, begin: str, end: str) -> str:
    m = re.search(rf'{re.escape(begin)}\n(.*?)\n{re.escape(end)}', text, re.S)
    if not m:
        raise AssertionError(f'missing block {begin}..{end} in:\n{text}')
    return m.group(1).strip() + '\n'


def verify_host_fingerprint(pub_text: str, guest_fp_line: str):
    with tempfile.NamedTemporaryFile('w', suffix='.pub', delete=False) as tf:
        tf.write(pub_text)
        pub_path = Path(tf.name)
    try:
        res = subprocess.run(['/usr/bin/ssh-keygen', '-lf', str(pub_path)],
                             capture_output=True, text=True, check=True)
        host_fp = res.stdout.strip().split()[1]
        if host_fp not in guest_fp_line:
            raise AssertionError(f'fingerprint mismatch: host={host_fp!r} guest={guest_fp_line!r}')
    finally:
        pub_path.unlink(missing_ok=True)


def run_suite(neva_tools: Path, kernel: Path, smp: int, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    session = RamQemuSession(neva_tools, kernel, smp, out_dir / 'uart.log')
    session.start()
    try:
        if not session.read_until(b'SILT_SESSION_READY: sh startup complete', timeout=90):
            raise TimeoutError('session never became ready')
        if not session.read_until(SESSION_PROMPT, timeout=30):
            raise TimeoutError('shell prompt never appeared')

        run_cmd(session, 'rm -rf /var/lib/shell/m5a && mkdir -p /var/lib/shell/m5a && cd /var/lib/shell/m5a', 'CLEAN')

        run_cmd(session, '/bin/ssh-keygen -t ed25519 -N "" -f id_ed25519 -C silt@neva', 'KG_ED', timeout=60)
        out = run_cmd(session, 'stat -c %a id_ed25519; stat -c %a id_ed25519.pub', 'PERM')
        if '600\n' not in out or '644\n' not in out:
            raise AssertionError(f'unexpected key permissions: {out!r}')
        pub_cap = run_cmd(session, 'echo BEGIN_PUB; cat id_ed25519.pub; echo END_PUB', 'PUB_ed25519')
        fp_cap = run_cmd(session, 'echo BEGIN_FP; /bin/ssh-keygen -lf id_ed25519.pub; echo END_FP', 'FP_ed25519')
        ed_pub = extract_block(pub_cap, 'BEGIN_PUB', 'END_PUB').strip()
        verify_host_fingerprint(ed_pub + '\n', extract_block(fp_cap, 'BEGIN_FP', 'END_FP'))

        run_cmd(session, '/bin/ssh-keygen -t ecdsa -b 256 -N "" -f id_ecdsa -C silt@neva', 'KG_EC', timeout=60)
        pub_cap = run_cmd(session, 'echo BEGIN_PUB; cat id_ecdsa.pub; echo END_PUB', 'PUB_ecdsa')
        fp_cap = run_cmd(session, 'echo BEGIN_FP; /bin/ssh-keygen -lf id_ecdsa.pub; echo END_FP', 'FP_ecdsa')
        verify_host_fingerprint(extract_block(pub_cap, 'BEGIN_PUB', 'END_PUB'), extract_block(fp_cap, 'BEGIN_FP', 'END_FP'))
        run_cmd(session, 'rm -f id_ecdsa id_ecdsa.pub', 'RM_EC')

        run_cmd(session, '/bin/ssh-keygen -t rsa -b 2048 -N "" -f id_rsa -C silt@neva', 'KG_RSA', timeout=120)
        pub_cap = run_cmd(session, 'echo BEGIN_PUB; cat id_rsa.pub; echo END_PUB', 'PUB_rsa')
        fp_cap = run_cmd(session, 'echo BEGIN_FP; /bin/ssh-keygen -lf id_rsa.pub; echo END_FP', 'FP_rsa')
        verify_host_fingerprint(extract_block(pub_cap, 'BEGIN_PUB', 'END_PUB'), extract_block(fp_cap, 'BEGIN_FP', 'END_FP'))
        run_cmd(session, 'rm -f id_rsa id_rsa.pub', 'RM_RSA')

        run_cmd(session, '/bin/ssh-keygen -t ed25519 -N "silt-pass-42" -f id_enc -C enc@neva', 'KG_ENC', timeout=60)
        out_y = run_cmd(session, '/bin/ssh-keygen -y -P "silt-pass-42" -f id_enc', 'ENC_Y', timeout=60)
        out_pub = run_cmd(session, 'cat id_enc.pub', 'ENC_PUB')
        pub_from_y = [ln.strip() for ln in out_y.splitlines() if ln.strip().startswith('ssh-ed25519 ')][-1]
        pub_from_file = [ln.strip() for ln in out_pub.splitlines() if ln.strip().startswith('ssh-ed25519 ')][-1]
        if pub_from_y.split()[:2] != pub_from_file.split()[:2]:
            raise AssertionError(f'encrypted key round-trip mismatch: {pub_from_y!r} vs {pub_from_file!r}')
        run_cmd(session, 'rm -f id_enc id_enc.pub', 'RM_ENC')

        run_cmd(session, 'echo "hello from neva silt" > msg', 'MSG')
        run_cmd(session, '/bin/ssh-keygen -Y sign -f id_ed25519 -n file msg', 'SIGN', timeout=60)
        sig_cap = run_cmd(session, 'echo BEGIN_SIG; cat msg.sig; echo END_SIG', 'SIGN_SIG')
        sig_text = extract_block(sig_cap, 'BEGIN_SIG', 'END_SIG')

        with tempfile.TemporaryDirectory(prefix='silt-m5a-verify-') as tmp:
            tmp_path = Path(tmp)
            allowed = tmp_path / 'allowed_signers'
            sig_file = tmp_path / 'msg.sig'
            allowed.write_text(f'silt@neva {ed_pub}\n')
            sig_file.write_text(sig_text)
            res = subprocess.run(
                ['/usr/bin/ssh-keygen', '-Y', 'verify', '-f', str(allowed),
                 '-I', 'silt@neva', '-n', 'file', '-s', str(sig_file)],
                input='hello from neva silt\n',
                capture_output=True, text=True, check=True,
            )
            if 'Good "file" signature' not in res.stdout + res.stderr:
                raise AssertionError(f'unexpected verify output: {res.stdout} {res.stderr}')

        run_cmd(session, 'rm -rf /var/lib/shell/m5a', 'CLEAN2')
        print(f'M5A QEMU PASS (smp={smp})')
    finally:
        session.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, default=Path('../neva-microkernel'))
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    image = Image(root / 'build/silt-rootfs.img')
    licence = image.contents(image.lookup('/usr/share/licenses/openssh/LICENCE'))
    if b'OpenSSH' not in licence and b'Tatu Ylonen' not in licence:
        raise AssertionError('OpenSSH LICENCE missing or unexpected in rootfs image')
    run_suite(args.neva_source / 'tools', args.kernel, args.smp, args.output)


if __name__ == '__main__':
    main()
