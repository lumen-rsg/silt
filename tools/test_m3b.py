#!/usr/bin/env python3
"""Verify M3b capability-scoped BSD sockets, mixed poll/select, DNS, and authd bridge."""
import argparse
from pathlib import Path
import re
import select
import socket as host_socket
import struct
import subprocess
import sys
import threading
import time
from release_boot import SESSION_PROMPT


def pick_free_port(kind: int) -> int:
    with host_socket.socket(host_socket.AF_INET, kind) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


class EchoServer(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.sock = host_socket.socket(host_socket.AF_INET, host_socket.SOCK_STREAM)
        self.sock.setsockopt(host_socket.SOL_SOCKET, host_socket.SO_REUSEADDR, 1)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.listen(4)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.stop_event = threading.Event()

    def run(self):
        while not self.stop_event.is_set():
            try:
                conn, _ = self.sock.accept()
            except TimeoutError:
                continue
            except OSError:
                break
            with conn:
                data = conn.recv(1024)
                if data:
                    conn.sendall(data)

    def stop(self):
        self.stop_event.set()
        self.sock.close()


class MockDnsServer(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.sock = host_socket.socket(host_socket.AF_INET, host_socket.SOCK_DGRAM)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.stop_event = threading.Event()

    def run(self):
        while not self.stop_event.is_set():
            try:
                pkt, addr = self.sock.recvfrom(512)
            except TimeoutError:
                continue
            except OSError:
                break
            if len(pkt) < 12:
                continue
            txid = pkt[:2]
            pos = 12
            while pos < len(pkt) and pkt[pos] != 0:
                pos += 1 + pkt[pos]
            if pos + 5 > len(pkt):
                continue
            question = pkt[12:pos + 5]
            resp = (
                txid
                + struct.pack('!HHHHH', 0x8180, 1, 1, 0, 0)
                + question
                + b'\xC0\x0C'
                + struct.pack('!HHIH', 1, 1, 60, 4)
                + host_socket.inet_aton('93.184.216.34')
            )
            self.sock.sendto(resp, addr)

    def stop(self):
        self.stop_event.set()
        self.sock.close()


class RamQemuSession:
    def __init__(self, neva_tools: Path, kernel: Path, smp: int, log_path: Path,
                 with_net: bool, fwd_port: int = 0):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-nographic', '-kernel', str(kernel),
            '-device', 'virtio-rng-device',
        ]
        if with_net:
            cmd += [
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


def run_headless(neva_tools: Path, kernel: Path, smp: int, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    session = RamQemuSession(neva_tools, kernel, smp, out_dir / 'uart.log', False)
    session.start()
    try:
        if not session.read_until(b'SILT_SESSION_READY: sh startup complete', timeout=90):
            raise TimeoutError('headless session never became ready')
        if not session.read_until(SESSION_PROMPT, timeout=30):
            raise TimeoutError('headless prompt never appeared')
        assert b'tcpipd: headless ready' in session.output
        out = run_cmd(session, '/bin/check-m3b all', 'M3B_DONE', timeout=45)
        for needle in ('M3B_INET: PASS', 'M3B_UDP_LOOPBACK: PASS',
                       'M3B_TCP_LOOPBACK: PASS', 'M3B_POLL_MIXED: PASS',
                       'M3B_AUTH_DENIED: PASS', 'M3B_ALL: PASS'):
            assert needle in out, f'missing {needle!r} in {out!r}'
    finally:
        session.kill()
    print(f'M3B QEMU PASS (smp={smp}, net=False)')


def run_virtio_net(neva_tools: Path, kernel: Path, smp: int, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    fwd_port = pick_free_port(host_socket.SOCK_STREAM)
    echo_srv = EchoServer()
    dns_srv = MockDnsServer()
    echo_srv.start()
    dns_srv.start()
    session = RamQemuSession(neva_tools, kernel, smp, out_dir / 'uart.log', True, fwd_port)
    session.start()
    try:
        if not session.read_until(b'SILT_SESSION_READY: sh startup complete', timeout=90):
            raise TimeoutError('net session never became ready')
        if not session.read_until(SESSION_PROMPT, timeout=30):
            raise TimeoutError('net prompt never appeared')
        if not session.read_until(b'tcpipd: DHCP bound, ip=10.0.2.15', timeout=15):
            raise TimeoutError('DHCP did not bind 10.0.2.15: ' + repr(session.output[-1500:]))

        out = run_cmd(session, '/bin/check-m3b all', 'M3B_ALL', timeout=45)
        assert 'M3B_ALL: PASS' in out

        out = run_cmd(session, f'/bin/check-m3b ext-tcp 10.0.2.2 {echo_srv.port}', 'M3B_ETCP', timeout=30)
        assert 'M3B_EXT_TCP: PASS' in out

        out = run_cmd(session, f'/bin/check-m3b ext-dns 10.0.2.2 {dns_srv.port} ssh.silt.test', 'M3B_EDNS', timeout=30)
        assert 'M3B_EXT_DNS: 93.184.216.34 PASS' in out

        # Host -> guest TCP via user-mode hostfwd
        start = len(session.output)
        session.send('/bin/check-m3b ext-listen 2222; echo M3B_ELISTEN:$?')
        if not session.read_until(b'M3B_LISTENING', timeout=20, start_offset=start):
            raise TimeoutError('ext-listen never started listening')
        with host_socket.create_connection(('127.0.0.1', fwd_port), timeout=5) as c:
            c.sendall(b'HOST_PING')
            reply = c.recv(64)
            assert reply == b'GUEST_ACK:HOST_PING', f'unexpected reply: {reply!r}'
        if not session.read_until(SESSION_PROMPT, timeout=20, start_offset=start):
            raise TimeoutError('ext-listen never returned to prompt')
        text = session.output[start:].decode('utf-8', errors='replace')
        assert 'M3B_EXT_LISTEN: PASS' in text and 'M3B_ELISTEN:0' in text
    finally:
        session.kill()
        echo_srv.stop()
        dns_srv.stop()
    print(f'M3B QEMU PASS (smp={smp}, net=True)')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, default=Path('../neva-microkernel'))
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--skip-headless', action='store_true')
    args = parser.parse_args()

    neva_tools = args.neva_source / 'tools'
    kernel = args.kernel.resolve()
    if not args.skip_headless:
        run_headless(neva_tools, kernel, args.smp, args.output / f'smp{args.smp}-headless')
    run_virtio_net(neva_tools, kernel, args.smp, args.output / f'smp{args.smp}-net')


if __name__ == '__main__':
    main()
