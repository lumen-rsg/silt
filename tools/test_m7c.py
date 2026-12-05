#!/usr/bin/env python3
"""Verify M7c native Wayland compositor (waylandd) + Virtio-GPU + Virtio-Input + clients in SMP4 QEMU."""

from __future__ import annotations

import argparse
from pathlib import Path
import socket
import subprocess
import sys
import time

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd, run_cmd_nonzero


class GuiQemuSession:
    def __init__(self, neva_tools: Path, kernel: Path, smp: int,
                 fwd_port: int, mon_sock: Path, log_path: Path):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            'qemu-system-aarch64', '-M', 'virt,gic-version=3',
            '-cpu', 'cortex-a72', '-smp', str(smp), '-m', '256M',
            '-display', 'none', '-serial', 'stdio',
            '-monitor', f'unix:{mon_sock},server,nowait',
            '-kernel', str(kernel),
            '-device', 'virtio-rng-device',
            '-device', 'virtio-gpu-device',
            '-device', 'virtio-keyboard-device',
            '-device', 'virtio-mouse-device',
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
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)

    def read_until(self, marker: bytes, timeout: float = 90,
                   start_offset: int = 0) -> bool:
        import select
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


class QemuMonitor:
    def __init__(self, sock_path: Path):
        self._sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        deadline = time.monotonic() + 10.0
        while True:
            try:
                self._sock.connect(str(sock_path))
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        self._sock.settimeout(5.0)
        self._drain()

    def _drain(self):
        try:
            while True:
                data = self._sock.recv(4096)
                if b'(qemu)' in data or not data:
                    break
        except TimeoutError:
            pass

    def cmd(self, text: str) -> str:
        self._sock.sendall((text + '\n').encode())
        buf = bytearray()
        end = time.monotonic() + 5.0
        while time.monotonic() < end:
            try:
                chunk = self._sock.recv(4096)
            except TimeoutError:
                break
            if not chunk:
                break
            buf.extend(chunk)
            if b'(qemu)' in buf:
                break
        return buf.decode('utf-8', errors='replace')

    def send_text(self, text: str):
        key_map = {
            ' ': 'spc',
            '_': 'shift-minus',
            '-': 'minus',
            '>': 'shift-dot',
            '/': 'slash',
            '.': 'dot',
            '\n': 'ret',
        }
        for ch in text:
            if ch in key_map:
                key = key_map[ch]
            elif 'A' <= ch <= 'Z':
                key = f'shift-{ch.lower()}'
            elif 'a' <= ch <= 'z' or '0' <= ch <= '9':
                key = ch
            else:
                raise ValueError(f'unsupported char in send_text: {ch!r}')
            self.cmd(f'sendkey {key}')
            time.sleep(0.03)

    def close(self):
        self._sock.close()


def parse_ppm(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    pos = 0
    tokens = []
    while len(tokens) < 4:
        while pos < len(data) and chr(data[pos]).isspace():
            pos += 1
        if data[pos:pos + 1] == b'#':
            while pos < len(data) and data[pos:pos + 1] != b'\n':
                pos += 1
            continue
        start = pos
        while pos < len(data) and not chr(data[pos]).isspace():
            pos += 1
        tokens.append(data[start:pos].decode())
    pos += 1  # single whitespace after maxval
    assert tokens[0] == 'P6', tokens
    w, h, maxval = int(tokens[1]), int(tokens[2]), int(tokens[3])
    assert maxval == 255, maxval
    rgb = data[pos:pos + w * h * 3]
    assert len(rgb) == w * h * 3, (len(rgb), w * h * 3)
    return w, h, rgb


def count_rgb(rgb: bytes, target: tuple[int, int, int]) -> int:
    pat = bytes(target)
    count = 0
    for i in range(0, len(rgb), 3):
        if rgb[i:i + 3] == pat:
            count += 1
    return count


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neva-source', type=Path, required=True)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--smp', type=int, default=4)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    mon_sock = args.output / 'qemu-mon.sock'
    if mon_sock.exists():
        mon_sock.unlink()

    fwd_port = pick_free_port()
    session = GuiQemuSession(
        args.neva_source / 'tools', args.kernel, args.smp,
        fwd_port, mon_sock, args.output / 'qemu.log',
    )
    session.start()
    mon = None
    try:
        if not session.read_until(SESSION_PROMPT, timeout=90):
            raise TimeoutError('guest did not reach shell prompt')
        if b'WAYLANDD_READY:' not in session.output:
            if not session.read_until(b'WAYLANDD_READY:', timeout=30):
                raise TimeoutError('waylandd did not emit WAYLANDD_READY')
        session.read_until(b'\n', timeout=5,
                           start_offset=session.output.find(b'WAYLANDD_READY:'))
        boot_text = session.output.decode('utf-8', errors='replace')
        assert 'initd: ready unit=waylandd.service' in boot_text, boot_text
        assert 'backend=virtio-gpu' in boot_text, boot_text
        assert 'inputs=2' in boot_text, boot_text
        print('[m7c] waylandd.service ready (virtio-gpu, 2 inputs): PASS')

        # Shell service must only have ReadOnlyNoExec access to /var/lib/wayland.
        run_cmd_nonzero(session, 'touch /var/lib/wayland/probe', 'WL_RO')
        print('[m7c] shell.service /var/lib/wayland RO confinement: PASS')

        mon = QemuMonitor(mon_sock)

        # 1. Test /bin/wl-simple-shm and verify RGBY quadrants on Virtio-GPU scanout.
        start_off = len(session.output)
        session.send('/bin/wl-simple-shm &')
        if not session.read_until(b'WL_SIMPLE_SHM_COMMITTED:', timeout=30,
                                  start_offset=start_off):
            raise TimeoutError('wl-simple-shm did not commit a frame')
        time.sleep(0.5)

        shm_ppm = args.output / 'shm.ppm'
        if shm_ppm.exists():
            shm_ppm.unlink()
        mon.cmd(f'screendump {shm_ppm}')
        for _ in range(40):
            if shm_ppm.exists() and shm_ppm.stat().st_size > 1000:
                break
            time.sleep(0.05)
        w, h, rgb = parse_ppm(shm_ppm)
        red = count_rgb(rgb, (0xE0, 0x20, 0x20))
        green = count_rgb(rgb, (0x20, 0xC0, 0x20))
        blue = count_rgb(rgb, (0x20, 0x40, 0xE0))
        yellow = count_rgb(rgb, (0xE0, 0xD0, 0x20))
        assert min(red, green, blue, yellow) > 5000, (
            f'missing RGBY quadrant pixels in {w}x{h} scanout: '
            f'R={red} G={green} B={blue} Y={yellow}')
        print(f'[m7c] wl-simple-shm Virtio-GPU screendump ({w}x{h} R={red} G={green} B={blue} Y={yellow}): PASS')

        run_cmd(session, 'kill %1; wait %1 2>/dev/null || true', 'SHM_STOP')

        # 2. Test /bin/wl-term + real Virtio-Keyboard input via QEMU monitor sendkey.
        start_off = len(session.output)
        session.send('/bin/wl-term &')
        if not session.read_until(b'WL_TERM_READY:', timeout=30,
                                  start_offset=start_off):
            raise TimeoutError('wl-term did not become ready')
        time.sleep(0.5)

        mon.send_text('echo M7C_KBD_OK > /var/lib/shell/kbd_proof\n')
        time.sleep(1.5)

        proof = run_cmd(session, 'cat /var/lib/shell/kbd_proof', 'KBD_PROOF')
        assert 'M7C_KBD_OK' in proof, proof
        print('[m7c] wl-term Virtio-Keyboard input -> PTY shell execution: PASS')

        term_ppm = args.output / 'term.ppm'
        if term_ppm.exists():
            term_ppm.unlink()
        mon.cmd(f'screendump {term_ppm}')
        for _ in range(40):
            if term_ppm.exists() and term_ppm.stat().st_size > 1000:
                break
            time.sleep(0.05)
        tw, th, trgb = parse_ppm(term_ppm)
        term_bg = count_rgb(trgb, (0x10, 0x14, 0x1A))
        term_fg = count_rgb(trgb, (0xE2, 0xE8, 0xF0))
        assert term_bg > 50000 and term_fg > 200, (
            f'expected wl-term pixels in {tw}x{th} scanout: bg={term_bg} fg={term_fg}')
        print(f'[m7c] wl-term Virtio-GPU screendump ({tw}x{th} bg={term_bg} fg={term_fg}): PASS')
        print('[m7c] SMP4 Wayland (Virtio-GPU + Virtio-Input + wl-simple-shm + wl-term): PASS')
    finally:
        if mon:
            mon.close()
        session.kill()


if __name__ == '__main__':
    main()
