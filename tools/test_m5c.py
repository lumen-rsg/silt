#!/usr/bin/env python3
"""Verify M5c OpenSSH 10.6p2 /bin/sshd, sshd-session, and sshd-auth end-to-end."""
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
            '-netdev', f'user,id=net0,hostfwd=tcp:127.0.0.1:{fwd_port}-:2222',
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


def write_guest_line(session: RamQemuSession, path: str, line: str,
                     marker_prefix: str, append: bool = True):
    # Keep each UART command under 90 chars for ttyd canonical buffer (128B limit).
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


def wait_guest_sshd(session: RamQemuSession, timeout: float = 30):
    deadline = time.monotonic() + timeout
    attempt = 0
    while time.monotonic() < deadline:
        attempt += 1
        out = run_cmd(session, 'cat sshd.log', f'L{attempt}')
        if 'Server listening' in out:
            return
        time.sleep(0.2)
    log_out = run_cmd(session, 'cat sshd.log', 'SSHD_LOG_FAIL')
    raise TimeoutError(f'sshd did not start listening within {timeout}s:\n{log_out}')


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
        rc = proc.poll()
        if rc is None:
            proc.kill()
            proc.wait(timeout=5)
            raise TimeoutError(f'PTY ssh timed out: {output.decode(errors="replace")}')
        return rc, bytes(output)
    finally:
        os.close(master)


def run_m5c(neva_source: Path, kernel: Path, smp: int, output_dir: Path):
    output_dir.mkdir(parents=True, exist_ok=True)
    fwd_port = pick_free_port()
    session = RamQemuSession(neva_source / 'tools', kernel, smp, fwd_port,
                             output_dir / 'qemu.log')
    session.start()
    try:
        if not session.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('guest did not reach shell prompt')

        run_cmd(session, 'mkdir -p /var/lib/shell/m5c && cd /var/lib/shell/m5c', 'CD_OK')

        # Generate host key and loopback client key in guest.
        run_cmd(session, "ssh-keygen -q -t ed25519 -N '' -f hk", 'HK_GEN', timeout=60)
        hk_out = run_cmd(session, 'echo HK_BEGIN; cat hk.pub; echo HK_END', 'HK_READ')
        hk_pub = extract_block(hk_out, 'HK_BEGIN', 'HK_END').strip()
        run_cmd(session, 'rm hk.pub', 'RM_HKPUB')

        run_cmd(session, "ssh-keygen -q -t ed25519 -N '' -f gck", 'GCK_GEN', timeout=60)

        with tempfile.TemporaryDirectory(prefix='silt-m5c-') as tmpdir_str:
            tmpdir = Path(tmpdir_str)
            ck = tmpdir / 'ck'
            subprocess.run(
                ['/usr/bin/ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', str(ck)],
                check=True,
            )
            ck_pub = (tmpdir / 'ck.pub').read_text().strip()

            host_kh = tmpdir / 'known_hosts'
            host_kh.write_text(f'[127.0.0.1]:{fwd_port} {hk_pub}\n')

            # Populate guest authorized_keys (ak) with host key + guest loopback key.
            write_guest_file(session, 'ak', [ck_pub], 'AK_HOST')
            run_cmd(session, 'cat gck.pub >> ak && rm gck.pub && chmod 600 ak', 'AK_FIN')

            # Configure guest sshd.
            sshd_cfg = [
                'Port 2222',
                'ListenAddress 0.0.0.0',
                'HostKey /var/lib/shell/m5c/hk',
                'AuthorizedKeysFile /var/lib/shell/m5c/ak',
                'PidFile none',
                'StrictModes no',
                'UseDNS no',
                'PubkeyAuthentication yes',
                'PasswordAuthentication yes',
                'KbdInteractiveAuthentication no',
                'AllowUsers session',
            ]
            write_guest_file(session, 'sshd_cfg', sshd_cfg, 'CFG')

            # Configure guest loopback ssh client.
            write_guest_file(session, 'kh', [f'[127.0.0.1]:2222 {hk_pub}'], 'GKH')
            sc_lines = [
                'UserKnownHostsFile /var/lib/shell/m5c/kh',
                'StrictHostKeyChecking yes',
                'IdentityFile /var/lib/shell/m5c/gck',
                'IdentitiesOnly yes',
                'BatchMode yes',
            ]
            write_guest_file(session, 'sc', sc_lines, 'GSC')

            # Launch sshd in background inside /var/lib/shell/m5c.
            run_cmd(
                session,
                '/bin/sshd -D -e -f /var/lib/shell/m5c/sshd_cfg > sshd.log 2>&1 & SSHD_PID=$!',
                'SSHD_START',
            )
            wait_guest_sshd(session, timeout=30)

            try:
                base = host_ssh_base(fwd_port, host_kh, ck)

                # 1. Host -> guest basic exec + pubkey auth + strict host key.
                r1 = subprocess.run(base + ['whoami && uname -a'],
                                    capture_output=True, text=True, timeout=30)
                assert r1.returncode == 0, f'basic exec failed ({r1.returncode}): {r1.stderr}'
                assert 'session' in r1.stdout and 'aarch64' in r1.stdout, r1.stdout
                print('[m5c] 1/7 host->guest exec + pubkey auth: PASS')

                # 2. Host -> guest with -C zlib compression.
                r2 = subprocess.run(base + ['-C', 'echo m5c_zlib_ok'],
                                    capture_output=True, text=True, timeout=30)
                assert r2.returncode == 0 and 'm5c_zlib_ok' in r2.stdout, (r2.returncode, r2.stdout, r2.stderr)
                print('[m5c] 2/7 host->guest zlib (-C): PASS')

                # 3. Host -> guest stdin/stdout pipe.
                payload = 'm5c_pipe_1\nm5c_pipe_2\n'
                r3 = subprocess.run(base + ['cat'], input=payload,
                                    capture_output=True, text=True, timeout=30)
                assert r3.returncode == 0 and r3.stdout == payload, (r3.returncode, r3.stdout, r3.stderr)
                print('[m5c] 3/7 host->guest stdin/stdout pipe: PASS')

                # 4. Host -> guest exit code propagation.
                r4 = subprocess.run(base + ['exit 9'],
                                    capture_output=True, text=True, timeout=30)
                assert r4.returncode == 9, f'expected rc=9, got {r4.returncode}: {r4.stderr}'
                print('[m5c] 4/7 host->guest exit code propagation: PASS')

                # 5. Host -> guest interactive PTY (-tt).
                rc5, out5 = run_host_ssh_pty(
                    base + ['-tt'],
                    [(b'$ ', b'test -t 0 && echo m5c_pty_ok; exit\n')],
                    timeout=30,
                )
                out5_s = out5.decode('utf-8', errors='replace')
                assert rc5 == 0 and 'm5c_pty_ok' in out5_s, (rc5, out5_s)
                print('[m5c] 5/7 host->guest interactive PTY (-tt): PASS')

                # 6. Host -> guest password auth fail-closed (authd bridge).
                pw_cmd = [
                    '/usr/bin/ssh',
                    '-p', str(fwd_port),
                    '-o', f'UserKnownHostsFile={host_kh}',
                    '-o', 'StrictHostKeyChecking=yes',
                    '-o', 'PreferredAuthentications=password',
                    '-o', 'PubkeyAuthentication=no',
                    '-o', 'NumberOfPasswordPrompts=1',
                    '-o', 'ConnectTimeout=15',
                    'session@127.0.0.1',
                    'echo should_not_run',
                ]
                rc6, out6 = run_host_ssh_pty(
                    pw_cmd,
                    [(b'password:', b'wrongpass\n')],
                    timeout=30,
                )
                out6_s = out6.decode('utf-8', errors='replace')
                assert rc6 != 0 and 'should_not_run' not in out6_s, (rc6, out6_s)
                print('[m5c] 6/7 host->guest password fail-closed: PASS')

                # 7. Guest -> guest loopback ssh.
                loop_out = run_cmd(
                    session,
                    "ssh -F sc -p 2222 session@127.0.0.1 'echo m5c_loop_ok'",
                    'LOOP_OK',
                    timeout=45,
                )
                assert 'm5c_loop_ok' in loop_out, loop_out
                print('[m5c] 7/7 guest->guest loopback ssh: PASS')
            except Exception:
                try:
                    err_log = run_cmd(session, 'cat sshd.log', 'SSHD_ERR_LOG', timeout=10)
                    print('=== sshd.log on failure ===\n' + err_log, file=sys.stderr)
                except Exception as log_exc:
                    print(f'failed to dump sshd.log: {log_exc}', file=sys.stderr)
                raise

            # 8. Clean teardown + capture sshd.log.
            run_cmd(session, 'kill $SSHD_PID || true', 'SSHD_KILL')
            run_cmd(session, 'cat sshd.log', 'SSHD_LOG')
            print(f'[m5c] SMP{smp} ALL PASS')
    finally:
        session.kill()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--neva-source', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    run_m5c(args.neva_source, args.kernel, args.smp, args.output)


if __name__ == '__main__':
    main()
