#!/usr/bin/env python3
"""Verify M21b: remaining GNOME Shell 51.2 runtime GI deps & headless boot."""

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


M21B_PKGS = [
    ("libgudev", "238"),
    ("gnome-desktop", "51.0"),
    ("nghttp2", "1.68.0"),
    ("libpsl", "0.21.5"),
    ("libsoup3", "3.6.6"),
    ("json-glib", "1.10.8"),
    ("geocode-glib", "3.26.4"),
    ("gweather-locations", "2026.2"),
    ("libgweather", "4.6.0"),
    ("libarchive", "3.8.6"),
    ("gnome-autoar", "0.4.5"),
]

# Keep every JS line <= 58 chars so printf cmd stays < 95 chars.
M21B_GI_JS = [
    'import GI from "gi://GIRepository?version=3.0";',
    'const R = GI.Repository.dup_default();',
    'R.prepend_search_path("/lib/mutter-51");',
    'R.prepend_search_path("/lib/gnome-shell");',
    'const p = "/lib/gnome-shell/girepository-1.0";',
    'R.prepend_search_path(p);',
    'import gi from "gi";',
    'gi.require("GUdev", "1.0");',
    'gi.require("GnomeQR", "4.0");',
    'gi.require("Soup", "3.0");',
    'gi.require("Json", "1.0");',
    'gi.require("GeocodeGlib", "2.0");',
    'gi.require("GWeather", "4.0");',
    'gi.require("GnomeAutoar", "0.1");',
    'gi.require("AccountsService", "1.0");',
    'gi.require("UPowerGlib", "1.0");',
    'gi.require("Geoclue", "2.0");',
    'gi.require("Gdm", "1.0");',
    'gi.require("IBus", "1.0");',
    'gi.require("St", "51");',
    'gi.require("Shell", "51");',
    'gi.require("Gvc", "1.0");',
    'gi.require("Shew", "0");',
    'const {default: GUdev} = await import("gi://GUdev");',
    'const {default: GnomeQR} = await import("gi://GnomeQR");',
    'const {default: Soup} = await import("gi://Soup");',
    'const {default: Json} = await import("gi://Json");',
    'const {default: Gc} = await import("gi://GeocodeGlib");',
    'const {default: GW} = await import("gi://GWeather");',
    'const {default: Ar} = await import("gi://GnomeAutoar");',
    'const {default: Acct} = await import("gi://AccountsService");',
    'const {default: UP} = await import("gi://UPowerGlib");',
    'const {default: Geo} = await import("gi://Geoclue");',
    'const {default: Gdm} = await import("gi://Gdm");',
    'const {default: IBus} = await import("gi://IBus");',
    'const {default: St} = await import("gi://St");',
    'const {default: Shell} = await import("gi://Shell");',
    'const {default: Gvc} = await import("gi://Gvc");',
    'const {default: Shew} = await import("gi://Shew");',
    'if (!GUdev.Client || !GnomeQR.generate_qr_code_sync)',
    '  throw new Error("gudev/qr");',
    'const msg = Soup.Message.new("GET", "https://ex.org");',
    'if (!Soup.Session || !msg || !Json.Parser)',
    '  throw new Error("soup/json");',
    'const loc = GW.Location.get_world();',
    'if (!Gc.Place || !loc || !Ar.Extractor)',
    '  throw new Error("geo/weather/autoar");',
    'if (!Acct.UserManager || !UP.Client || !Geo.Simple)',
    '  throw new Error("m21a");',
    'if (!Gdm.Client || !IBus.Bus || !St.Widget)',
    '  throw new Error("gdm/ibus/st");',
    'if (!Shell.Global || !Gvc.MixerControl)',
    '  throw new Error("shell/gvc");',
    'if (!Shew.ExternalWindow || !Shew.WindowExporter)',
    '  throw new Error("shew");',
    'print("M21B_GI_ALL: OK");',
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
            disk_img = td_path / "silt-m21b.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=512)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m21b.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M21B_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M21B_UPD", timeout=180)
                o0 = run_cmd(q, "/bin/pkg install -y gnome-shell", "M21B_INS0", timeout=3600)
                assert "committed" in o0, o0
                run_cmd(q, "/bin/pkg clean", "M21B_CLN0", timeout=120)
                run_cmd(q, "pk1='accountsservice upower geoclue2 gdm ibus'", "M21B_P1", timeout=30)
                o1 = run_cmd(q, "/bin/pkg install -y $pk1", "M21B_INS1", timeout=1800)
                assert "committed" in o1, o1
                run_cmd(q, "pk2='libgudev libsoup3 geocode-glib libgweather'", "M21B_P2", timeout=30)
                o2 = run_cmd(q, "/bin/pkg install -y $pk2 gnome-autoar", "M21B_INS2", timeout=1800)
                assert "committed" in o2, o2
                run_cmd(q, "/bin/pkg clean", "M21B_CLN", timeout=120)

                run_cmd(q, "ls -la /lib/gweather-locations/Locations.bin", "M21B_GWBIN", timeout=30)

                _write_lines(q, "/tmp/m.mjs", M21B_GI_JS, "M21B_JS")
                gi_out = run_cmd(q, "/bin/gjs -m /tmp/m.mjs", "M21B_GJS", timeout=240)
                assert "M21B_GI_ALL: OK" in gi_out, gi_out
                run_cmd(q, "rm -f /tmp/m.mjs", "M21B_CLEAN", timeout=30)

                run_cmd(
                    q,
                    "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell",
                    "M21B_SCH",
                    timeout=60,
                )
                run_cmd(q, "mkdir -p /var/lib/shell/run && chmod 700 /var/lib/shell/run", "M21B_DIR", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/run", "M21B_E0", timeout=30)
                run_cmd(q, "export XDG_DATA_DIRS=/usr/share GSETTINGS_SCHEMA_DIR=/var/lib/shell", "M21B_E1", timeout=30)
                run_cmd(q, "export GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1 GTK_A11Y=none", "M21B_E2", timeout=30)
                run_cmd(q, "export MUTTER_DEBUG_DUMMY_MODE_SPECS=320x240 MESA_SHADER_CACHE_DISABLE=true", "M21B_E3", timeout=30)

                _write_lines(
                    q,
                    "/tmp/d.sh",
                    [
                        "#!/bin/sh",
                        "exec /bin/dbus-daemon --session --nofork --nopidfile \\",
                        "--address=unix:path=/var/lib/shell/dbus.sock",
                    ],
                    "M21B_DSH",
                )
                run_cmd(q, "sh /tmp/d.sh >/var/lib/shell/d.log 2>&1 & DP=$!", "M21B_DGO", timeout=30)
                run_cmd(
                    q,
                    "sleep 1 && export DBUS_SESSION_BUS_ADDRESS=unix:path=/var/lib/shell/dbus.sock",
                    "M21B_DBUS",
                    timeout=30,
                )

                _write_lines(
                    q,
                    "/tmp/gs.sh",
                    [
                        "#!/bin/sh",
                        "exec /bin/gnome-shell --wayland --headless \\",
                        "--virtual-monitor 320x240",
                    ],
                    "M21B_GSH",
                )
                run_cmd(q, "sh /tmp/gs.sh >/var/lib/shell/gs.log 2>&1 & GP=$!", "M21B_GGO", timeout=30)

                _write_lines(
                    q,
                    "/tmp/w.sh",
                    [
                        "i=0; while [ $i -lt 90 ]; do",
                        "ls /var/lib/shell/run/wayland-* >/dev/null 2>&1 && {",
                        "  echo GS_SOCK_OK; exit 0; }",
                        'kill -0 "$1" 2>/dev/null || { echo GS_EXITED; exit 1; }',
                        "i=$((i+1)); sleep 1; done; echo GS_TIMEOUT",
                    ],
                    "M21B_WSH",
                )
                wait_out = run_cmd(q, 'sh /tmp/w.sh "$GP"', "M21B_WS", timeout=150)
                run_cmd(q, "kill $GP $DP 2>/dev/null || true; wait $GP 2>/dev/null || true", "M21B_STOP", timeout=30)
                run_cmd(q, "ls -la /var/lib/shell/run", "M21B_RUNLS", timeout=30)
                gs_log = run_cmd(q, "cat /var/lib/shell/gs.log", "M21B_GSLOG", timeout=30)
                print(f"=== gnome-shell log ===\n{gs_log}\n=== end gs.log ===")
                assert "GS_SOCK_OK" in wait_out, f"gnome-shell failed ({wait_out}):\n{gs_log}"

                for pkg, ver in M21B_PKGS:
                    vout = run_cmd(q, f"/bin/pkg verify {pkg}", f"M21B_V_{pkg}", timeout=1200)
                    assert f"OK {pkg}-{ver}" in vout, vout
            except Exception:
                log_p = td_path / "m21b.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m21b.log (last 100 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-100:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("[m21b] GNOME Shell 51.2 full GI closure + headless boot (SMP4) PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
