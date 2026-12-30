#!/usr/bin/env python3
"""Verify M5c-2 initd-supervised sshd.service end-to-end."""
import argparse
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import socket as host_socket
import subprocess
import sys
import tempfile
import termios
import time
from release_boot import SESSION_PROMPT


class RamQemuSession:
    def __init__(self, neva_tools: Path, kernel: Path, smp: int, fwd_port: int, log_path: Path):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-nographic', '-kernel', str(kernel),
            '-device', 'virtio-rng-device',
            '-netdev', f'user,id=net0,hostfwd=tcp:127.0.0.1:{fwd_port}-:22',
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

    def read_until(self, marker: bytes, timeout: float = 90, start_offset: int = 0) -> bool:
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

    def drain(self, duration: float = 0.2):
        end = time.monotonic() + duration
        while time.monotonic() < end:
            if select.select([self._proc.stdout], [], [], 0.05)[0]:
                chunk = self._proc.stdout.read1(65536)
                if not chunk:
                    break
                self.output.extend(chunk)
                self._log.write(chunk)
                self._log.flush()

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


def run_cmd_nonzero(session: RamQemuSession, cmd: str, marker: str, timeout: float = 30) -> str:
    start = len(session.output)
    session.send(cmd + '; echo ' + marker + ':$?')
    if not session.read_until(SESSION_PROMPT, timeout=timeout, start_offset=start):
        raise TimeoutError(f'timeout running {cmd!r}')
    text = session.output[start:].decode('utf-8', errors='replace').replace('\r\n', '\n')
    m = re.search(rf'{re.escape(marker)}:(\d+)', text)
    if not m or int(m.group(1)) == 0:
        raise AssertionError(f'command {cmd!r} unexpectedly succeeded:\n{text}')
    return text


def pick_free_port() -> int:
    with host_socket.socket(host_socket.AF_INET, host_socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def write_guest_line(session: RamQemuSession, path: str, line: str,
                     marker_prefix: str, append: bool = True):
    op = '>>' if append else '>'
    chunks = [line[i:i + 48] for i in range(0, len(line), 48)] or ['']
    for idx, chunk in enumerate(chunks):
        cur_op = op if idx > 0 or append else '>'
        escaped = chunk.replace("'", "'\"'\"'")
        run_cmd(session, f"printf '%s' '{escaped}' {cur_op} {path}",
                f'{marker_prefix}_{idx}')
    run_cmd(session, f"echo '' >> {path}", f'{marker_prefix}_NL')


def write_guest_file(session: RamQemuSession, path: str, lines: list[str], marker_prefix: str):
    run_cmd(session, f": > {path}", f'{marker_prefix}_CLR')
    for idx, line in enumerate(lines):
        write_guest_line(session, path, line, f'{marker_prefix}_{idx}', append=True)


def wait_host_ssh_banner(port: int, timeout: float = 30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with host_socket.create_connection(('127.0.0.1', port), timeout=2.0) as sock:
                sock.settimeout(2.0)
                banner = sock.recv(64)
                if banner.startswith(b'SSH-2.0-'):
                    return
        except OSError:
            pass
        time.sleep(0.25)
    raise TimeoutError(f'sshd.service did not present SSH-2.0 banner on port {port}')


def host_ssh_base(port: int, known_hosts: Path, identity: Path) -> list[str]:
    return [
        '/usr/bin/ssh',
        '-p', str(port),
        '-i', str(identity),
        '-o', 'IdentitiesOnly=yes',
        '-o', f'UserKnownHostsFile={known_hosts}',
        '-o', 'StrictHostKeyChecking=yes',
        '-o', 'BatchMode=yes',
        '-o', 'ConnectTimeout=15',
        'session@127.0.0.1',
    ]


def run_host_ssh_pty(args: list[str], interactions: list[tuple[bytes, bytes]],
                     timeout: float = 30) -> tuple[int, bytes]:
    master, slave = pty.openpty()

    def attach_ctty():
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

    proc = subprocess.Popen(
        args,
        stdin=slave,
        stdout=slave,
        stderr=slave,
        close_fds=True,
        preexec_fn=attach_ctty,
    )
    os.close(slave)
    output = bytearray()
    pending = list(interactions)
    try:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r, _, _ = select.select([master], [], [], 0.1)
            if master in r:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                output.extend(chunk)
                if pending and pending[0][0] in output:
                    _, reply = pending.pop(0)
                    os.write(master, reply)
            if proc.poll() is not None:
                while select.select([master], [], [], 0.05)[0]:
                    try:
                        chunk = os.read(master, 4096)
                    except OSError:
                        break
                    if not chunk:
                        break
                    output.extend(chunk)
                break
        remaining = max(0.0, deadline - time.monotonic())
        try:
            rc = proc.wait(timeout=remaining if remaining > 0 else 0.1)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
            raise TimeoutError(f'PTY ssh timed out: {output.decode(errors="replace")}')
        return rc, bytes(output)
    finally:
        os.close(master)


def run_m5c_service(neva_source: Path, kernel: Path, smp: int, output_dir: Path):
    output_dir.mkdir(parents=True, exist_ok=True)
    fwd_port = pick_free_port()
    session = RamQemuSession(neva_source / 'tools', kernel, smp, fwd_port,
                             output_dir / 'qemu.log')
    session.start()
    try:
        if not session.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('guest did not reach shell prompt')
        if (b'SSHD_SERVICE: starting /bin/sshd on port 22' not in session.output
                and not session.read_until(
                    b'SSHD_SERVICE: starting /bin/sshd on port 22',
                    timeout=90)):
            raise TimeoutError('sshd.service did not start /bin/sshd')

        boot_text = session.output.decode('utf-8', errors='replace').replace('\r\n', '\n')
        assert 'initd: ready unit=sshd.service' in boot_text, boot_text
        assert 'SSHD_SERVICE: starting /bin/sshd on port 22' in boot_text, boot_text
        m = re.search(r'SSHD_HOSTKEY:\s+(ssh-ed25519\s+\S+)', boot_text)
        assert m, f'missing SSHD_HOSTKEY line in boot output:\n{boot_text}'
        hk_pub = m.group(1).strip()
        print('[m5c-service] boot + initd ready unit=sshd.service: PASS')

        # Verify shell.service cannot see sshd.service's /etc/ssh or PrivateTmp key.
        run_cmd_nonzero(session, 'cat /etc/ssh/sshd_config', 'ISO_CFG')
        run_cmd_nonzero(session, 'cat /etc/ssh/ssh_host_ed25519_key', 'ISO_KEY')
        run_cmd_nonzero(session, 'cat /tmp/ssh_host_ed25519_key', 'ISO_TMP')
        print('[m5c-service] shell.service isolation from /etc/ssh & sshd /tmp: PASS')

        run_cmd(session, 'cd /var/lib/shell', 'CD_OK')
        run_cmd(session, "ssh-keygen -q -t ed25519 -N '' -f gck", 'GCK_GEN', timeout=60)

        with tempfile.TemporaryDirectory(prefix='silt-m5c2-') as tmpdir_str:
            tmpdir = Path(tmpdir_str)
            ck = tmpdir / 'ck'
            subprocess.run(
                ['/usr/bin/ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', str(ck)],
                check=True,
            )
            ck_pub = (tmpdir / 'ck.pub').read_text().strip()

            host_kh = tmpdir / 'known_hosts'
            host_kh.write_text(f'[127.0.0.1]:{fwd_port} {hk_pub}\n')

            write_guest_file(session, 'authorized_keys', [ck_pub], 'AK_HOST')
            run_cmd(session, 'cat gck.pub >> authorized_keys && rm gck.pub && chmod 600 authorized_keys', 'AK_FIN')

            write_guest_file(session, 'kh', [f'127.0.0.1 {hk_pub}'], 'GKH')
            sc_lines = [
                'UserKnownHostsFile /var/lib/shell/kh',
                'StrictHostKeyChecking yes',
                'IdentityFile /var/lib/shell/gck',
                'IdentitiesOnly yes',
                'BatchMode yes',
            ]
            write_guest_file(session, 'sc', sc_lines, 'GSC')

            wait_host_ssh_banner(fwd_port, timeout=30)

            base = host_ssh_base(fwd_port, host_kh, ck)

            # 1. Host -> sshd.service basic exec + pubkey auth + strict host key.
            r1 = subprocess.run(base + ['whoami && uname -a'],
                                capture_output=True, text=True, timeout=30)
            assert r1.returncode == 0, f'basic exec failed ({r1.returncode}): {r1.stderr}'
            assert 'session' in r1.stdout and 'aarch64' in r1.stdout, r1.stdout
            print('[m5c-service] 1/7 host->sshd.service exec + pubkey auth: PASS')

            # 2. SSH session capability isolation (/etc/shadow denied, /var/lib/shell RO).
            r2 = subprocess.run(
                base + ['cat /etc/shadow || touch /var/lib/shell/ssh_ro_probe'],
                capture_output=True, text=True, timeout=30)
            assert r2.returncode != 0, f'expected capability denial, got rc=0: {r2.stdout}'
            print('[m5c-service] 2/7 ssh session /etc/shadow & RO /var/lib/shell isolation: PASS')

            # 3. Host -> sshd.service with -C zlib compression.
            r3 = subprocess.run(base + ['-C', 'echo m5c2_zlib_ok'],
                                capture_output=True, text=True, timeout=30)
            assert r3.returncode == 0 and 'm5c2_zlib_ok' in r3.stdout, (r3.returncode, r3.stdout, r3.stderr)
            print('[m5c-service] 3/7 host->sshd.service zlib (-C): PASS')

            # 4. Stdin/stdout pipe + exit code propagation.
            payload = 'm5c2_pipe_1\nm5c2_pipe_2\n'
            r4a = subprocess.run(base + ['cat'], input=payload,
                                 capture_output=True, text=True, timeout=30)
            assert r4a.returncode == 0 and r4a.stdout == payload, (r4a.returncode, r4a.stdout, r4a.stderr)
            r4b = subprocess.run(base + ['exit 11'],
                                 capture_output=True, text=True, timeout=30)
            assert r4b.returncode == 11, f'expected rc=11, got {r4b.returncode}'
            print('[m5c-service] 4/7 pipe + exit code propagation: PASS')

            # 5. Interactive PTY (-tt).
            rc5, out5 = run_host_ssh_pty(
                base + ['-tt'],
                [(b'$ ', b'test -t 0 && echo m5c2_pty_ok; exit\n')],
                timeout=30,
            )
            out5_s = out5.decode('utf-8', errors='replace')
            assert rc5 == 0 and b'm5c2_pty_ok\r\n' in out5, (rc5, out5)
            session.drain(0.3)
            assert b'Setting tty modes failed' not in session.output, (
                'sshd-session failed to apply PTY tty modes')
            print('[m5c-service] 5/7 interactive PTY (-tt): PASS')

            # 6. Hardened sshd_config defaults (SC-SEC-02):
            #    - PasswordAuthentication no: password auth rejected fail-closed.
            #    - PermitRootLogin no / AllowUsers session: root login rejected.
            pw_cmd = [
                '/usr/bin/ssh',
                '-p', str(fwd_port),
                '-o', f'UserKnownHostsFile={host_kh}',
                '-o', 'StrictHostKeyChecking=yes',
                '-o', 'PreferredAuthentications=password',
                '-o', 'PubkeyAuthentication=no',
                '-o', 'BatchMode=yes',
                '-o', 'ConnectTimeout=15',
                'session@127.0.0.1',
                'echo should_not_run',
            ]
            r6a = subprocess.run(pw_cmd, capture_output=True, text=True, timeout=30)
            combined6a = r6a.stdout + r6a.stderr
            assert r6a.returncode != 0 and 'should_not_run' not in combined6a, (
                r6a.returncode, combined6a)
            assert 'Permission denied' in combined6a and 'publickey' in combined6a, (
                f'expected PasswordAuthentication no rejection, got:\n{combined6a}')

            root_cmd = [
                '/usr/bin/ssh',
                '-p', str(fwd_port),
                '-i', str(ck),
                '-o', 'IdentitiesOnly=yes',
                '-o', f'UserKnownHostsFile={host_kh}',
                '-o', 'StrictHostKeyChecking=yes',
                '-o', 'BatchMode=yes',
                '-o', 'ConnectTimeout=15',
                'root@127.0.0.1',
                'echo should_not_run',
            ]
            r6b = subprocess.run(root_cmd, capture_output=True, text=True, timeout=30)
            combined6b = r6b.stdout + r6b.stderr
            assert r6b.returncode != 0 and 'should_not_run' not in combined6b, (
                r6b.returncode, combined6b)
            print('[m5c-service] 6/7 hardened sshd (PasswordAuthentication no + PermitRootLogin no): PASS')

            # 7. Guest -> sshd.service loopback (127.0.0.1:22).
            loop_out = run_cmd(
                session,
                "ssh -F /var/lib/shell/sc -p 22 session@127.0.0.1 'echo m5c2_loop_ok'",
                'LOOP_OK',
                timeout=45,
            )
            assert 'm5c2_loop_ok' in loop_out, loop_out
            print('[m5c-service] 7/7 guest->sshd.service loopback: PASS')

            # Clean up temporary files in /var/lib/shell.
            run_cmd(session, 'rm -f /var/lib/shell/authorized_keys /var/lib/shell/gck /var/lib/shell/kh /var/lib/shell/sc', 'CLEAN')
            print(f'[m5c-service] SMP{smp} ALL PASS')
    finally:
        session.kill()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--neva-source', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    run_m5c_service(args.neva_source, args.kernel, args.smp, args.output)


if __name__ == '__main__':
    main()
