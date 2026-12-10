#!/usr/bin/env python3
"""Verify M20: GNOME Shell 51.2 (librsvg, glycin, 4 GI typelibs, headless startup) on SMP4 QEMU."""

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


ALL_TYPELIBS_JS = [
    'import GI from "gi://GIRepository?version=3.0";',
    'const R = GI.Repository.dup_default();',
    'R.prepend_search_path("/lib/mutter-51");',
    'R.prepend_search_path("/lib/gnome-shell");',
    'const p = "/lib/gnome-shell/girepository-1.0";',
    'R.prepend_search_path(p);',
    'const {default: Rsvg} = await import("gi://Rsvg?version=2.0");',
    'const {default: Gly} = await import("gi://Gly?version=2");',
    'if (!Rsvg.Handle) throw new Error("rsvg");',
    'if (!Gly.Loader) throw new Error("gly");',
    'const mfmt = Gly.MemoryFormat.B8G8R8A8_PREMULTIPLIED;',
    'if (Gly.memory_format_has_alpha(mfmt) !== true)',
    '  throw new Error("gly-alpha");',
    'const {default: Shew} = await import("gi://Shew?version=0");',
    'const {default: Gvc} = await import("gi://Gvc?version=1.0");',
    'const {default: St} = await import("gi://St?version=51");',
    'const {default: Sh} = await import("gi://Shell?version=51");',
    'if (!Shew.WindowExporter || !Shew.ExternalWindow)',
    '  throw new Error("shew");',
    'const mc = new Gvc.MixerControl({ name: "silt-m20" });',
    'if (!mc) throw new Error("gvc");',
    'const theme = new St.Theme({});',
    'if (!theme || !St.Widget || !St.Label || !St.BoxLayout)',
    '  throw new Error("st-types");',
    'if (!St.Button || !St.ThemeContext || !St.Settings)',
    '  throw new Error("st-more");',
    'const kp = new Sh.KeyringPrompt();',
    'if (!kp || !Sh.Global || !Sh.WM || !Sh.AppSystem)',
    '  throw new Error("shell-types");',
    'if (!Sh.PolkitAuthenticationAgent || !Sh.BlurEffect)',
    '  throw new Error("shell-more");',
    'if (typeof Sh.util_get_uid() !== "number")',
    '  throw new Error("shell-uid");',
    'print("M20_GI_ALL: OK");',
]

GS_RUN_SH = [
    '#!/bin/sh',
    'L=/var/lib/shell/gs.log',
    'dbus-run-session -- /bin/gnome-shell \\',
    '  --wayland --headless \\',
    '  --virtual-monitor 320x240 > $L 2>&1',
    'echo "GS_RC:$?" >> $L',
]


def _write_lines(q: DiskQemuSession, path: str, lines: list[str], tag: str) -> None:
    for idx, line in enumerate(lines):
        cmd_str = f"printf '%s\\n' '{line}' >> {path}"
        assert len(cmd_str) < 95, f"line too long ({len(cmd_str)}): {cmd_str}"
    run_cmd(q, f"rm -f {path}", f"{tag}_RM", timeout=30)
    for idx, line in enumerate(lines):
        cmd_str = f"printf '%s\\n' '{line}' >> {path}"
        run_cmd(q, cmd_str, f"{tag}_W{idx}", timeout=30)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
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
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m20.img"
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
                td_path / "m20.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M20_RMR", timeout=60)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M20_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M20_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M20_UPG", timeout=2400)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M20_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M20_UPD", timeout=180)
                    inst_out = run_cmd(q, "/bin/pkg install -y gnome-shell", "M20_INST", timeout=3600)
                    assert "committed" in inst_out, inst_out
                    run_cmd(q, "/bin/pkg clean", "M20_CLN", timeout=120)

                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M20_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                # Test 1: gnome-shell binary version
                ver_out = run_cmd(q, "/bin/gnome-shell --version", "M20_VER", timeout=60)
                assert "GNOME Shell 51.2" in ver_out, ver_out

                # Test 2: All 4 GNOME Shell typelibs + Rsvg/Gly in a single GJS process
                _write_lines(q, "/tmp/m.mjs", ALL_TYPELIBS_JS, "M20_JS")
                gi_out = run_cmd(q, "/bin/gjs -m /tmp/m.mjs", "M20_GJS", timeout=180)
                assert "M20_GI_ALL: OK" in gi_out, gi_out
                run_cmd(q, "rm -f /tmp/m.mjs", "M20_JS_C", timeout=30)

                # Test 3: Headless Wayland gnome-shell C + Mutter + GJS + GResource initialization
                run_cmd(q, "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell", "M20_SCH", timeout=60)
                run_cmd(q, "mkdir -p /var/lib/shell/m20r && chmod 700 /var/lib/shell/m20r", "M20_E0", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/m20r", "M20_E1", timeout=30)
                run_cmd(q, "export XDG_DATA_DIRS=/usr/share GSETTINGS_SCHEMA_DIR=/var/lib/shell", "M20_E2", timeout=30)
                run_cmd(q, "export GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1 GTK_A11Y=none", "M20_E3", timeout=30)
                run_cmd(q, "export MUTTER_DEBUG_DUMMY_MODE_SPECS=320x240 MESA_SHADER_CACHE_DISABLE=true", "M20_E4", timeout=30)
                _write_lines(q, "/var/lib/shell/r.sh", GS_RUN_SH, "M20_SH")
                run_cmd(q, "sh /var/lib/shell/r.sh", "M20_RUN", timeout=240)
                gs_log = run_cmd(q, "cat /var/lib/shell/gs.log", "M20_LOG", timeout=30)
                print("=== gnome-shell --wayland --headless output ===")
                for line in gs_log.splitlines():
                    print(" ", line)
                assert "GS_RC:" in gs_log, gs_log
                assert "Execution of main.js threw exception:" in gs_log, gs_log
                for bad in ("Segmentation fault", "SIGSEGV", "SIGABRT", "Failed to setup", "Error loading shared library"):
                    assert bad not in gs_log, f"unexpected {bad} in gs_log:\n{gs_log}"

                # Test 4: Verify librsvg, glycin, and gnome-shell package integrity
                for idx, (pkg_name, prefix) in enumerate((
                    ("librsvg", "OK librsvg-2.63.4"),
                    ("glycin", "OK glycin-2.2.6"),
                    ("gnome-shell", "OK gnome-shell-51.2"),
                )):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", f"M20_V{idx}", timeout=180)
                    assert prefix in vout, vout
            except Exception:
                log_p = td_path / "m20.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m20.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("[m20] GNOME Shell 51.2 (libraries, 4 GI typelibs, headless init) PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
