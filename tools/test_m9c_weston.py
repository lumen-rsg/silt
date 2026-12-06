#!/usr/bin/env python3
"""Verify M9c upstream Weston 14.0.0 with native silt-backend.so (Virtio-GPU + Virtio-Input) in SMP4 QEMU."""

from __future__ import annotations

import argparse
from pathlib import Path
import time

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd, run_cmd_nonzero
from test_m7c import GuiQemuSession, QemuMonitor, count_rgb, parse_ppm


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
        if b'WESTON_SILT_READY:' not in session.output:
            if not session.read_until(b'WESTON_SILT_READY:', timeout=30):
                raise TimeoutError('Weston did not emit WESTON_SILT_READY')
        session.read_until(b'\n', timeout=5,
                           start_offset=session.output.find(b'WESTON_SILT_READY:'))
        boot_text = session.output.decode('utf-8', errors='replace')
        assert 'initd: ready unit=waylandd.service' in boot_text, boot_text
        assert 'backend=virtio-gpu' in boot_text, boot_text
        assert 'inputs=2' in boot_text, boot_text
        print('[m9c-weston] waylandd.service running Weston 14.0.0 (virtio-gpu, 2 inputs): PASS')

        run_cmd_nonzero(session, 'touch /var/lib/wayland/probe', 'WL_RO')
        print('[m9c-weston] shell.service /var/lib/wayland RO confinement: PASS')

        mon = QemuMonitor(mon_sock)

        # 1. Verify /bin/wl-simple-shm RGBY quadrants on Virtio-GPU scanout via Weston + Pixman.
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
        print(f'[m9c-weston] wl-simple-shm Virtio-GPU screendump ({w}x{h} R={red} G={green} B={blue} Y={yellow}): PASS')

        run_cmd(session, 'kill %1; wait %1 2>/dev/null || true', 'SHM_STOP')

        # 2. Verify /bin/wl-term + real Virtio-Keyboard input through Weston seat + kiosk-shell.
        start_off = len(session.output)
        session.send('/bin/wl-term &')
        if not session.read_until(b'WL_TERM_READY:', timeout=30,
                                  start_offset=start_off):
            raise TimeoutError('wl-term did not become ready')
        time.sleep(0.8)

        mon.send_text('echo M9C_WESTON_KBD_OK > /var/lib/shell/kbd_proof\n')
        time.sleep(1.5)

        proof = run_cmd(session, 'cat /var/lib/shell/kbd_proof', 'KBD_PROOF')
        assert 'M9C_WESTON_KBD_OK' in proof, proof
        print('[m9c-weston] wl-term Virtio-Keyboard input -> PTY shell execution: PASS')
        print('[m9c-weston] SMP4 Weston 14.0.0 + silt-backend.so (Virtio-GPU + Virtio-Input): PASS')
    finally:
        if mon:
            mon.close()
        session.kill()


if __name__ == '__main__':
    main()
