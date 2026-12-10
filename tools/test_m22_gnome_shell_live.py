#!/usr/bin/env python3
"""Verify M22: GNOME Settings Daemon 51.1 + Live GNOME Shell 51.2 + Wayland client."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession
from test_m11ab_ports import build_disk_image, start_http_server


M22_VERIFY_PKGS = [
    ("gdm", "51.2"),
    ("gnome-desktop", "51.0"),
    ("libnotify", "0.8.9"),
    ("libogg", "1.3.6"),
    ("libvorbis", "1.3.7"),
    ("libcanberra", "0.30"),
    ("gnome-settings-daemon", "51.1"),
    ("gnome-shell", "51.2"),
]

# Query org.gnome.Shell D-Bus properties while GNOME Shell is live.
DBUS_QUERY_JS = [
    'import GLib from "gi://GLib";',
    'import Gio from "gi://Gio";',
    'const bus = Gio.DBus.session;',
    'const r = bus.call_sync(',
    '  "org.gnome.Shell", "/org/gnome/Shell",',
    '  "org.freedesktop.DBus.Properties", "GetAll",',
    '  new GLib.Variant("(s)", ["org.gnome.Shell"]),',
    '  null, Gio.DBusCallFlags.NONE, 60000, null);',
    'const p = r.deepUnpack()[0];',
    'const ver = p.ShellVersion.deepUnpack();',
    'const mode = p.Mode.deepUnpack();',
    'print(`SHELL_DBUS ver=${ver} mode=${mode}`);',
    'if (ver !== "51.2" || mode !== "user")',
    '  throw new Error("unexpected props");',
    'print("M22_DBUS_SHELL: OK");',
]

# Present a live Adw.ApplicationWindow on GNOME Shell's wayland-0 and await tick.
ADW_WIN_JS = [
    'import Gio from "gi://Gio";',
    'import GLib from "gi://GLib";',
    'import Gtk from "gi://Gtk?version=4.0";',
    'import Adw from "gi://Adw?version=1";',
    'const f = Gio.ApplicationFlags.NON_UNIQUE;',
    'const app = new Adw.Application({ flags: f });',
    'let ok = false;',
    'GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 120, () => {',
    '  app.quit();',
    '  return GLib.SOURCE_REMOVE;',
    '});',
    'app.connect("activate", () => {',
    '  const win = new Adw.ApplicationWindow({',
    '    application: app, title: "M22",',
    '    default_width: 240, default_height: 160,',
    '  });',
    '  const bar = new Adw.HeaderBar();',
    '  const tv = new Adw.ToolbarView();',
    '  tv.add_top_bar(bar);',
    '  tv.set_content(new Gtk.Label({ label: "Live Shell" }));',
    '  win.set_content(tv);',
    '  win.connect("map", () => {',
    '    win.add_tick_callback(() => {',
    '      ok = true;',
    '      print("M22_GS_ADW_WIN: OK");',
    '      app.quit();',
    '      return GLib.SOURCE_REMOVE;',
    '    });',
    '    win.queue_draw();',
    '  });',
    '  win.present();',
    '});',
    'app.run([]);',
    'if (!ok) throw new Error("window did not tick");',
]


def _write_lines(q: DiskQemuSession, path: str, lines: list[str], tag: str) -> None:
    for line in lines:
        cmd_str = f"printf '%s\\n' '{line}' >> {path}"
        assert len(cmd_str) < 95, f"line too long ({len(cmd_str)}): {cmd_str}"
    run_cmd(q, f"rm -f {path}", f"{tag}_RM", timeout=30)
    for idx, line in enumerate(lines):
        run_cmd(q, f"printf '%s\\n' '{line}' >> {path}", f"{tag}_W{idx}", timeout=30)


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
        try:
            disk_img = td_path / "silt-m22.img"
            if args.reuse_disk:
                shutil.copy2(args.reuse_disk, disk_img)
            else:
                build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=512)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m22.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M22_RMR", timeout=60)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M22_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M22_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M22_UPG", timeout=2400)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M22_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M22_UPD", timeout=180)
                    inst_out = run_cmd(q, "/bin/pkg install -y gnome-shell", "M22_INST", timeout=3600)
                    assert "committed" in inst_out, inst_out
                    run_cmd(q, "/bin/pkg clean", "M22_CLN", timeout=120)

                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M22_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                run_cmd(
                    q,
                    "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell",
                    "M22_SCH",
                    timeout=60,
                )
                run_cmd(q, "mkdir -p /var/lib/shell/run && chmod 700 /var/lib/shell/run", "M22_DIR", timeout=30)
                run_cmd(q, "cd /var/lib/shell", "M22_CD", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/run", "M22_E0", timeout=30)
                run_cmd(q, "export XDG_DATA_DIRS=/usr/share GSETTINGS_SCHEMA_DIR=/var/lib/shell", "M22_E1", timeout=30)
                run_cmd(q, "export GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1 GTK_A11Y=none", "M22_E2", timeout=30)
                run_cmd(q, "export MUTTER_DEBUG_DUMMY_MODE_SPECS=320x240 MESA_SHADER_CACHE_DISABLE=true", "M22_E3", timeout=30)

                _write_lines(
                    q,
                    "d.sh",
                    [
                        "#!/bin/sh",
                        "exec /bin/dbus-daemon --session --nofork --nopidfile \\",
                        "--address=unix:path=/var/lib/shell/dbus.sock",
                    ],
                    "M22_DSH",
                )
                run_cmd(q, "sh d.sh >d.log 2>&1 & DP=$!", "M22_DGO", timeout=30)
                run_cmd(
                    q,
                    "sleep 1 && export DBUS_SESSION_BUS_ADDRESS=unix:path=/var/lib/shell/dbus.sock",
                    "M22_DBUS",
                    timeout=30,
                )

                _write_lines(
                    q,
                    "sd.sh",
                    [
                        "#!/bin/sh",
                        "exec /bin/dbus-daemon --session --nofork --nopidfile \\",
                        "--address=unix:path=/var/lib/shell/sysdbus.sock",
                    ],
                    "M22_SDSH",
                )
                run_cmd(q, "sh sd.sh >sd.log 2>&1 & SP=$!", "M22_SDGO", timeout=30)
                run_cmd(
                    q,
                    "sleep 1 && export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/var/lib/shell/sysdbus.sock",
                    "M22_SDBUS",
                    timeout=30,
                )

                _write_lines(
                    q,
                    "gs.sh",
                    [
                        "#!/bin/sh",
                        "exec /bin/gnome-shell --wayland --headless \\",
                        "--virtual-monitor 320x240",
                    ],
                    "M22_GSH",
                )
                run_cmd(q, "sh gs.sh >gs.log 2>&1 & GP=$!", "M22_GGO", timeout=30)

                _write_lines(
                    q,
                    "w.sh",
                    [
                        "i=0; while [ $i -lt 120 ]; do",
                        'case "$(cat /var/lib/shell/gs.log)" in',
                        '*"GNOME Shell started"*) echo GS_LIVE_OK; exit 0 ;;',
                        "esac",
                        'kill -0 "$1" 2>/dev/null || { echo GS_EXITED; exit 0; }',
                        "i=$((i+1)); sleep 5; done; echo GS_TIMEOUT",
                    ],
                    "M22_WSH",
                )
                wait_out = run_cmd(q, 'sh w.sh "$GP"', "M22_WS", timeout=750)
                gs_log = run_cmd(q, "cat /var/lib/shell/gs.log", "M22_GSLOG", timeout=30)
                print(f"=== gnome-shell log ===\n{gs_log}\n=== end gs.log ===")
                if "GS_LIVE_OK" not in wait_out:
                    d_log = run_cmd(q, "cat /var/lib/shell/d.log", "M22_DLOG", timeout=30)
                    print(f"=== dbus log ===\n{d_log}\n=== end d.log ===")
                    sd_log = run_cmd(q, "cat /var/lib/shell/sd.log", "M22_SDLOG", timeout=30)
                    print(f"=== sysdbus log ===\n{sd_log}\n=== end sd.log ===")
                assert "GS_LIVE_OK" in wait_out, f"gnome-shell failed ({wait_out}):\n{gs_log}"
                for bad in (
                    "Execution of main.js threw exception:",
                    "Segmentation fault",
                    "SIGSEGV",
                    "SIGABRT",
                    "Error loading shared library",
                ):
                    assert bad not in gs_log, f"unexpected {bad} in gs_log:\n{gs_log}"

                _write_lines(q, "dbus.mjs", DBUS_QUERY_JS, "M22_QJS")
                dbus_out = run_cmd(q, "/bin/gjs -m dbus.mjs", "M22_QRUN", timeout=120)
                assert "M22_DBUS_SHELL: OK" in dbus_out, dbus_out

                run_cmd(q, "export WAYLAND_DISPLAY=wayland-0 GDK_BACKEND=wayland", "M22_WE0", timeout=30)
                run_cmd(q, "export GSK_RENDERER=cairo GDK_DISABLE=gl,vulkan", "M22_WE1", timeout=30)
                _write_lines(q, "win.mjs", ADW_WIN_JS, "M22_AJS")
                win_out = run_cmd(q, "/bin/gjs -m win.mjs", "M22_ARUN", timeout=240)
                assert "M22_GS_ADW_WIN: OK" in win_out, win_out

                run_cmd(q, "kill $GP $DP $SP 2>/dev/null || true; wait $GP 2>/dev/null || true", "M22_STOP", timeout=30)
                run_cmd(q, "cd /", "M22_CDROOT", timeout=30)

                for pkg, ver in M22_VERIFY_PKGS:
                    vout = run_cmd(q, f"/bin/pkg verify {pkg}", f"M22_V_{pkg}", timeout=1200)
                    assert f"OK {pkg}-{ver}" in vout, vout
            except Exception:
                log_p = td_path / "m22.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m22.log (last 100 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-100:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("[m22] GNOME Settings Daemon 51.1 + Live GNOME Shell 51.2 (SMP4) PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
