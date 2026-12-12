#!/usr/bin/env python3
"""Verify M23: Mutter Silt Wayland-Host Presenter + Live GNOME Shell 51.2 on VirtIO-GPU & VirtIO-Input."""

from __future__ import annotations

import argparse
from collections import Counter
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m7c import GuiQemuSession, QemuMonitor, count_rgb, parse_ppm
from test_m11ab_ports import build_disk_image, start_http_server


# Bright-red GTK4 + Libadwaita window presented on GNOME Shell's wayland-0.
RED_ADW_JS = [
    'import Gio from "gi://Gio";',
    'import GLib from "gi://GLib";',
    'import Gtk from "gi://Gtk?version=4.0";',
    'import Adw from "gi://Adw?version=1";',
    'import Gdk from "gi://Gdk?version=4.0";',
    'const f = Gio.ApplicationFlags.NON_UNIQUE;',
    'const app = new Adw.Application({ flags: f });',
    'let mapped = false;',
    'GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 180, () => {',
    '  app.quit();',
    '  return GLib.SOURCE_REMOVE;',
    '});',
    'app.connect("activate", () => {',
    '  const css = new Gtk.CssProvider();',
    '  css.load_from_string(',
    '    "*{background:#e02020;background-image:none;}");',
    '  const d = Gdk.Display.get_default();',
    '  Gtk.StyleContext.add_provider_for_display(d, css, 800);',
    '  const win = new Adw.ApplicationWindow({',
    '    application: app, title: "M23",',
    '    default_width: 240, default_height: 160,',
    '  });',
    '  const box = new Gtk.Box();',
    '  win.set_content(box);',
    '  win.connect("map", () => {',
    '    win.add_tick_callback(() => {',
    '      if (!mapped) {',
    '        mapped = true;',
    '        GLib.timeout_add(GLib.PRIORITY_DEFAULT, 800, () => {',
    '          GLib.file_set_contents("adw.ok", "1");',
    '          print("M23_ADW_SHOWN");',
    '          return GLib.SOURCE_REMOVE;',
    '        });',
    '      }',
    '      return GLib.SOURCE_CONTINUE;',
    '    });',
    '    win.queue_draw();',
    '  });',
    '  win.maximize();',
    '  win.present();',
    '});',
    'app.run([]);',
    'if (!mapped) throw new Error("red adw window not mapped");',
]


class DiskGuiQemuSession(GuiQemuSession):
    def __init__(
        self,
        neva_tools: Path,
        kernel: Path,
        disk_img: Path,
        smp: int,
        fwd_port: int,
        mon_sock: Path,
        log_path: Path,
    ):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command

        cmd = [
            "qemu-system-aarch64",
            "-M",
            "virt,gic-version=3",
            "-cpu",
            "cortex-a72",
            "-smp",
            str(smp),
            "-m",
            "512M",
            "-display",
            "none",
            "-serial",
            "stdio",
            "-monitor",
            f"unix:{mon_sock},server,nowait",
            "-kernel",
            str(kernel),
            "-drive",
            f"file={disk_img},format=raw,if=none,id=hd0",
            "-device",
            "virtio-blk-device,drive=hd0",
            "-device",
            "virtio-rng-device",
            "-device",
            "virtio-gpu-device",
            "-device",
            "virtio-keyboard-device",
            "-device",
            "virtio-mouse-device",
            "-netdev",
            f"user,id=net0,hostfwd=tcp:127.0.0.1:{fwd_port}-:22",
            "-device",
            "virtio-net-device,netdev=net0",
        ]
        self._prepared_ctx = prepared_qemu_command(cmd, kernel)
        self._log_path = log_path
        self._log = None
        self._proc = None
        self.output = bytearray()


def _write_lines(q: DiskGuiQemuSession, path: str, lines: list[str], tag: str) -> None:
    for line in lines:
        cmd_str = f"printf '%s\\n' '{line}' >> {path}"
        assert len(cmd_str) < 95, f"line too long ({len(cmd_str)}): {cmd_str}"
    run_cmd(q, f"rm -f {path}", f"{tag}_RM", timeout=30)
    for idx, line in enumerate(lines):
        run_cmd(q, f"printf '%s\\n' '{line}' >> {path}", f"{tag}_W{idx}", timeout=30)


def _screendump(mon: QemuMonitor, out_ppm: Path) -> tuple[int, int, bytes]:
    if out_ppm.exists():
        out_ppm.unlink()
    mon.cmd(f"screendump {out_ppm}")
    last_sz = -1
    for _ in range(80):
        if out_ppm.exists():
            sz = out_ppm.stat().st_size
            if sz > 1000 and sz == last_sz:
                break
            last_sz = sz
        time.sleep(0.05)
    return parse_ppm(out_ppm)


def _count_non_black(rgb: bytes) -> int:
    n = 0
    for i in range(0, len(rgb), 3):
        if rgb[i] or rgb[i + 1] or rgb[i + 2]:
            n += 1
    return n


def _count_reddish(rgb: bytes) -> int:
    n = 0
    for i in range(0, len(rgb), 3):
        if rgb[i] >= 0xB8 and rgb[i + 1] <= 0x48 and rgb[i + 2] <= 0x48:
            n += 1
    return n


def _count_diff(rgb_a: bytes, rgb_b: bytes) -> int:
    n = 0
    limit = min(len(rgb_a), len(rgb_b))
    for i in range(0, limit, 3):
        if rgb_a[i:i + 3] != rgb_b[i:i + 3]:
            n += 1
    return n


def _top_colors(rgb: bytes, limit: int = 8) -> list[tuple[tuple[int, int, int], int]]:
    counts: Counter[tuple[int, int, int]] = Counter()
    for i in range(0, len(rgb), 3):
        px = (rgb[i], rgb[i + 1], rgb[i + 2])
        if px != (0, 0, 0):
            counts[px] += 1
    return counts.most_common(limit)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument(
        "--kernel",
        type=Path,
        default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"),
    )
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--save-disk", type=Path, default=None)
    ap.add_argument("--reuse-disk", type=Path, default=None)
    args = ap.parse_args()

    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)
        subprocess.run(
            [sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)],
            check=True,
        )

        httpd, http_port = start_http_server(repo_dir)
        mon: QemuMonitor | None = None
        try:
            disk_img = td_path / "silt-m23.img"
            if args.reuse_disk:
                shutil.copy2(args.reuse_disk, disk_img)
            else:
                build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=512)
            mon_sock = td_path / "qemu-mon.sock"
            q = DiskGuiQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                mon_sock,
                td_path / "m23.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")
                if b"WESTON_SILT_READY:" not in q.output:
                    if not q.read_until(b"WESTON_SILT_READY:", timeout=30):
                        raise TimeoutError("Weston did not emit WESTON_SILT_READY")
                q.read_until(b"\n", timeout=5, start_offset=q.output.find(b"WESTON_SILT_READY:"))
                boot_txt = q.output.decode("utf-8", errors="replace")
                assert "backend=virtio-gpu" in boot_txt, boot_txt
                assert "inputs=2" in boot_txt, boot_txt
                mon = QemuMonitor(mon_sock)

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M23_RMR", timeout=60)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M23_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M23_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M23_UPG", timeout=2400)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M23_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M23_UPD", timeout=180)
                    inst_out = run_cmd(q, "/bin/pkg install -y gnome-shell", "M23_INST", timeout=3600)
                    assert "committed" in inst_out, inst_out
                    run_cmd(q, "/bin/pkg clean", "M23_CLN", timeout=120)

                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M23_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                run_cmd(q, "mkdir -p /var/lib/shell/run && chmod 700 /var/lib/shell/run", "M23_DIR", timeout=30)
                run_cmd(q, "cd /var/lib/shell", "M23_CD", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/run", "M23_E0", timeout=30)
                run_cmd(q, "export XDG_DATA_DIRS=/usr/share GSETTINGS_SCHEMA_DIR=/var/lib/shell", "M23_E1", timeout=30)
                run_cmd(q, "export GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1 GTK_A11Y=none", "M23_E2", timeout=30)
                run_cmd(q, "export GSK_RENDERER=cairo GDK_DISABLE=gl,vulkan", "M23_E3", timeout=30)
                _write_lines(q, "app.mjs", RED_ADW_JS, "M23_AJS")

                run_cmd(q, "GNOME_RES=320x240 /bin/start-gnome >gs.log 2>&1 & GP=$!", "M23_GO", timeout=30)

                _write_lines(
                    q,
                    "w.sh",
                    [
                        "i=0; while [ $i -lt 120 ]; do",
                        'L="$(cat /var/lib/shell/gs.log)"',
                        'case "$L" in *"GNOME Shell started"*SILT_MUTTER_PRESENT:*)',
                        "  echo GS_PRESENT_OK; exit 0 ;; esac",
                        'case "$L" in *SILT_MUTTER_PRESENT:*"GNOME Shell started"*)',
                        "  echo GS_PRESENT_OK; exit 0 ;; esac",
                        'kill -0 "$1" 2>/dev/null || { echo GS_EXITED; exit 0; }',
                        "i=$((i+1)); sleep 5; done; echo GS_TIMEOUT",
                    ],
                    "M23_WSH",
                )
                wait_out = run_cmd(q, 'sh w.sh "$GP"', "M23_WS", timeout=750)
                gs_log = run_cmd(q, "cat /var/lib/shell/gs.log", "M23_GSLOG1", timeout=30)
                print(f"=== gnome-shell log ===\n{gs_log}\n=== end gs.log ===")
                assert "GS_PRESENT_OK" in wait_out, f"gnome-shell presenter failed ({wait_out}):\n{gs_log}"

                time.sleep(1.5)
                dw, dh, drgb = _screendump(mon, td_path / "gnome_desktop.ppm")
                non_black = _count_non_black(drgb)
                print(f"[m23] GNOME desktop VirtIO-GPU screendump: {dw}x{dh}, non_black={non_black}")
                assert non_black > 5000, f"desktop scanout mostly black: non_black={non_black}"

                run_cmd(q, "ls -la /var/lib/shell/run && kill -0 $GP && echo GP_ALIVE", "M23_CHK", timeout=30)
                run_cmd(q, "export WAYLAND_DISPLAY=wayland-0 GDK_BACKEND=wayland", "M23_W0", timeout=30)
                run_cmd(q, "export DBUS_SESSION_BUS_ADDRESS=unix:path=/var/lib/shell/dbus.sock", "M23_W1", timeout=30)
                run_cmd(q, "export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/var/lib/shell/sysdbus.sock", "M23_W2", timeout=30)
                run_cmd(q, "export MESA_SHADER_CACHE_DISABLE=true", "M23_W3", timeout=30)
                run_cmd(q, 'echo "W=$WAYLAND_DISPLAY R=$XDG_RUNTIME_DIR B=$GDK_BACKEND"', "M23_ENV", timeout=30)

                _write_lines(
                    q,
                    "r.sh",
                    [
                        "#!/bin/sh",
                        "/bin/gjs -m app.mjs 2>app.err",
                        'echo "M23_ADW_EXIT:$?"',
                    ],
                    "M23_RSH",
                )
                run_cmd(q, "rm -f adw.ok app.err", "M23_ACLR", timeout=30)
                start_off = len(q.output)
                run_cmd(q, "sh r.sh & AP=$!", "M23_AGO", timeout=30)
                deadline = time.monotonic() + 420
                while time.monotonic() < deadline:
                    if q.read_until(b"M23_ADW_SHOWN", timeout=2.0, start_offset=start_off):
                        break
                    if b"M23_ADW_EXIT:" in q.output[start_off:]:
                        break
                if b"M23_ADW_SHOWN" not in q.output[start_off:]:
                    app_err = run_cmd(q, "cat app.err", "M23_AERR", timeout=30)
                    print(f"=== app.err ===\n{app_err}\n=== end app.err ===")
                    dbg_out = run_cmd(q, "ls -la /var/lib/shell/run; kill -0 $GP; tail -n 40 gs.log", "M23_DBG", timeout=30)
                    print(f"=== dbg ===\n{dbg_out}\n=== end dbg ===")
                    raise TimeoutError("red Adw window did not render M23_ADW_SHOWN")

                aw = ah = 0
                argb = b""
                red_px = reddish = diff_px = 0
                for _ in range(10):
                    time.sleep(2.5)
                    aw, ah, argb = _screendump(mon, td_path / "gnome_app.ppm")
                    red_px = count_rgb(argb, (0xE0, 0x20, 0x20))
                    reddish = _count_reddish(argb)
                    diff_px = _count_diff(argb, drgb)
                    if reddish > 2000:
                        break
                print(
                    f"[m23] Live Adw window on GNOME Shell VirtIO-GPU: "
                    f"{aw}x{ah}, exact_red={red_px}, reddish={reddish}, diff_vs_desktop={diff_px}"
                )
                if reddish <= 2000:
                    print(f"[m23] desktop top colors: {_top_colors(drgb)}")
                    print(f"[m23] app top colors: {_top_colors(argb)}")
                    app_err = run_cmd(q, "cat app.err", "M23_AERR2", timeout=30)
                    print(f"=== app.err ===\n{app_err}\n=== end app.err ===")
                    gs_tail = run_cmd(q, "tail -n 30 gs.log", "M23_GSTAIL", timeout=30)
                    print(f"=== gs.log tail ===\n{gs_tail}\n=== end gs.log tail ===")
                assert reddish > 2000 and diff_px > 2000, (
                    f"missing red Adw window pixels in {aw}x{ah} scanout: "
                    f"exact_red={red_px}, reddish={reddish}, diff={diff_px}"
                )

                mon.cmd("sendkey a")
                time.sleep(0.2)
                mon.cmd("sendkey ret")
                time.sleep(0.5)
                mon.cmd("mouse_move 40 40")
                time.sleep(0.2)
                mon.cmd("mouse_move 20 20")
                time.sleep(0.2)
                mon.cmd("mouse_button 1")
                time.sleep(0.1)
                mon.cmd("mouse_button 0")
                time.sleep(1.5)

                run_cmd(q, "kill $AP 2>/dev/null || true", "M23_APPSTOP", timeout=30)
                gs_log2 = run_cmd(q, "cat /var/lib/shell/gs.log", "M23_GSLOG2", timeout=30)
                assert "SILT_MUTTER_KEY:" in gs_log2, f"VirtIO-Keyboard event missing in gs.log:\n{gs_log2}"
                assert "SILT_MUTTER_PTR:" in gs_log2, f"VirtIO-Mouse pointer event missing in gs.log:\n{gs_log2}"
                assert "SILT_MUTTER_BTN:" in gs_log2, f"VirtIO-Mouse button event missing in gs.log:\n{gs_log2}"

                run_cmd(q, "kill $GP 2>/dev/null || true; wait $GP 2>/dev/null || true", "M23_STOP", timeout=30)
                run_cmd(q, "cd /", "M23_CDR", timeout=30)
                for pkg, ver in (("mutter", "51.2"), ("gnome-shell", "51.2")):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg}", f"M23_V_{pkg}", timeout=1200)
                    assert f"OK {pkg}-{ver}" in vout, vout
            except Exception:
                log_p = td_path / "m23.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m23.log (last 100 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-100:]), file=sys.stderr)
                raise
            finally:
                if mon:
                    mon.close()
                q.kill()
        finally:
            httpd.shutdown()

    print("[m23] GNOME Shell 51.2 Live VirtIO-GPU Display + VirtIO-Input (SMP4) PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
