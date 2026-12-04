#!/usr/bin/env python3
"""Verify M5b OpenSSH 10.6p2 /bin/ssh client end-to-end against host sshd."""
import argparse
import os
from pathlib import Path
import re
import select
import socket as host_socket
import subprocess
import sys
import tempfile
import time
from release_boot import SESSION_PROMPT


class RamQemuSession:
    def __init__(self, neva_tools: Path, kernel: Path, smp: int, log_path: Path):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-nographic', '-kernel', str(kernel),
            '-device', 'virtio-rng-device',
            '-netdev', 'user,id=net0',
            '-device', 'virtio-net-device,netdev=net0',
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


def run_cmd(session: RamQemuSession, cmd: str, marker: str,
            expected_rc: int = 0, timeout: float = 60) -> str:
    start = len(session.output)
    session.send(cmd + '; echo ' + marker + ':$?')
    if not session.read_until(SESSION_PROMPT, timeout=timeout, start_offset=start):
        raise TimeoutError(f'timeout running {cmd!r}: {session.output[start:].decode(errors="replace")}')
    text = session.output[start:].decode('utf-8', errors='replace').replace('\r\n', '\n')
    m = re.search(rf'{re.escape(marker)}:(\d+)', text)
    if not m or int(m.group(1)) != expected_rc:
        raise AssertionError(f'command {cmd!r} expected rc={expected_rc}, got:\n{text}')
    return text


def extract_block(text: str, begin: str, end: str) -> str:
    m = re.search(rf'{re.escape(begin)}\n(.*?)\n{re.escape(end)}', text, re.S)
    if not m:
        raise AssertionError(f'missing block {begin}..{end} in:\n{text}')
    return m.group(1).strip() + '\n'


def pick_free_port() -> int:
    with host_socket.socket(host_socket.AF_INET, host_socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def run_suite(neva_tools: Path, kernel: Path, smp: int, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    session = RamQemuSession(neva_tools, kernel, smp, out_dir / 'uart.log')
    session.start()
    sshd_proc = None
    sshd_log = (out_dir / 'sshd.log').open('w')
    tmp_dir = tempfile.TemporaryDirectory(prefix='silt-m5b-sshd-')
    try:
        if not session.read_until(b'SILT_SESSION_READY: sh startup complete', timeout=90):
            raise TimeoutError('session never became ready')
        if not session.read_until(SESSION_PROMPT, timeout=30):
            raise TimeoutError('shell prompt never appeared')
        if not session.read_until(b'tcpipd: DHCP bound, ip=10.0.2.15', timeout=15):
            raise TimeoutError('DHCP did not bind 10.0.2.15: ' + repr(session.output[-1500:]))

        run_cmd(session, 'rm -rf /var/lib/shell/m5b && mkdir -p /var/lib/shell/m5b && cd /var/lib/shell/m5b', 'PREP')
        run_cmd(session, '/bin/ssh-keygen -t ed25519 -N "" -f id_ed25519 -C silt@neva', 'KG', timeout=60)
        pub_cap = run_cmd(session, 'echo BEGIN_PUB; cat id_ed25519.pub; echo END_PUB', 'PUB')
        client_pub = extract_block(pub_cap, 'BEGIN_PUB', 'END_PUB')

        host_dir = Path(tmp_dir.name)
        subprocess.run(['/usr/bin/ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', str(host_dir / 'host_ed25519')], check=True)
        host_pub = (host_dir / 'host_ed25519.pub').read_text().strip()
        authkeys = host_dir / 'authorized_keys'
        authkeys.write_text(client_pub)
        authkeys.chmod(0o600)

        port = pick_free_port()
        sshd_cfg = host_dir / 'sshd_config'
        sshd_cfg.write_text(
            f'Port {port}\n'
            'ListenAddress 127.0.0.1\n'
            f'HostKey {host_dir / "host_ed25519"}\n'
            'PidFile none\n'
            f'AuthorizedKeysFile {authkeys}\n'
            'PasswordAuthentication no\n'
            'KbdInteractiveAuthentication no\n'
            'PubkeyAuthentication yes\n'
            'UsePAM no\n'
            'StrictModes no\n'
            'PrintMotd no\n'
            'PrintLastLog no\n'
            'Subsystem sftp internal-sftp\n'
        )
        sshd_proc = subprocess.Popen(
            ['/usr/sbin/sshd', '-D', '-e', '-f', str(sshd_cfg)],
            stdout=sshd_log, stderr=subprocess.STDOUT,
        )
        for _ in range(50):
            if sshd_proc.poll() is not None:
                raise RuntimeError(f'host sshd exited early ({sshd_proc.returncode}); see {out_dir / "sshd.log"}')
            try:
                with host_socket.create_connection(('127.0.0.1', port), timeout=0.2):
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise TimeoutError('host sshd never started listening')

        host_user = os.getlogin()
        key_type, key_b64 = host_pub.split()[:2]
        run_cmd(session, f"printf '[10.0.2.2]:{port} ' > known_hosts", 'KH1')
        run_cmd(session, f"printf '{key_type} {key_b64}\\n' >> known_hosts", 'KH2')
        cfg_lines = (
            'Host h',
            'HostName 10.0.2.2',
            f'Port {port}',
            f'User {host_user}',
            'IdentityFile /var/lib/shell/m5b/id_ed25519',
            'UserKnownHostsFile /var/lib/shell/m5b/known_hosts',
            'StrictHostKeyChecking yes',
            'BatchMode yes',
            'ControlMaster no',
        )
        run_cmd(session, ': > cfg', 'CFG0')
        for idx, line in enumerate(cfg_lines, 1):
            run_cmd(session, f"echo '{line}' >> cfg", f'CFG{idx}')

        # 1. Remote exec + strict host key + pubkey auth
        out = run_cmd(session, "/bin/ssh -F cfg h 'echo M5B_EXEC_OK; uname -s'", 'EXEC', timeout=60)
        if 'M5B_EXEC_OK' not in out or 'Linux' not in out:
            raise AssertionError(f'unexpected exec output:\n{out}')

        # 2. Zlib compression (-C)
        out = run_cmd(session, "/bin/ssh -F cfg -C h 'echo M5B_ZLIB_OK'", 'ZLIB', timeout=60)
        if 'M5B_ZLIB_OK' not in out:
            raise AssertionError(f'unexpected zlib output:\n{out}')

        # 3. Stdin/stdout pipe
        out = run_cmd(session, 'echo silt-pipe-42 | /bin/ssh -F cfg h cat', 'PIPE', timeout=60)
        if 'silt-pipe-42' not in out:
            raise AssertionError(f'unexpected pipe output:\n{out}')

        # 4. Exit code propagation
        run_cmd(session, "/bin/ssh -F cfg h 'exit 7'", 'EXIT7', expected_rc=7, timeout=60)

        # 5. Interactive PTY (-tt)
        start = len(session.output)
        session.send('/bin/ssh -F cfg -tt h; echo M5B_PTY_RC:$?')
        time.sleep(1.5)
        session.send('echo M5B_PTY_OK; exit')
        if not session.read_until(SESSION_PROMPT, timeout=60, start_offset=start):
            raise TimeoutError('timeout in interactive PTY ssh session: '
                               + session.output[start:].decode(errors='replace'))
        pty_text = session.output[start:].decode('utf-8', errors='replace').replace('\r\n', '\n')
        if 'M5B_PTY_OK' not in pty_text or 'M5B_PTY_RC:0' not in pty_text:
            raise AssertionError(f'interactive PTY check failed:\n{pty_text}')

        out = run_cmd(session, 'echo AFTER_PTY_OK', 'AFTER')
        if 'AFTER_PTY_OK' not in out:
            raise AssertionError(f'local shell damaged after PTY:\n{out}')

        run_cmd(session, 'cd / && rm -rf /var/lib/shell/m5b', 'CLEAN')
        print(f'M5B QEMU PASS (smp={smp})')
    finally:
        session.kill()
        if sshd_proc is not None:
            sshd_proc.terminate()
            try:
                sshd_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                sshd_proc.kill()
        sshd_log.close()
        tmp_dir.cleanup()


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
