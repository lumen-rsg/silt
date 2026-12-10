#!/usr/bin/env python3
"""Verify M17: ICU 78.3 + GObject Introspection + SpiderMonkey 140 + GJS 1.90.2 live in SMP4 QEMU."""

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


GI_TEST_JS = [
    'import GLib from "gi://GLib";',
    'import GObject from "gi://GObject";',
    'import Gio from "gi://Gio";',
    'GLib.set_prgname("m17-probe");',
    'if (GLib.get_prgname() !== "m17-probe")',
    '  throw new Error("prgname");',
    'const p = GLib.build_filenamev(["/usr", "share"]);',
    'if (p !== "/usr/share") throw new Error("filenamev");',
    'const f = Gio.File.new_for_path("/etc/os-release");',
    'if (!f.query_exists(null)) throw new Error("os-release");',
    'const E = GObject.registerClass({',
    '  Signals: { ping: { param_types: [GObject.TYPE_INT] } },',
    '}, class E extends GObject.Object {});',
    'const obj = new E();',
    'let got = 0;',
    'obj.connect("ping", (_o, v) => { got = v; });',
    'obj.emit("ping", 42);',
    'if (got !== 42) throw new Error("signal");',
    'const loop = new GLib.MainLoop(null, false);',
    'let fired = false;',
    'GLib.timeout_add(GLib.PRIORITY_DEFAULT, 20, () => {',
    '  fired = true;',
    '  loop.quit();',
    '  return GLib.SOURCE_REMOVE;',
    '});',
    'loop.run();',
    'if (!fired) throw new Error("timeout");',
    'print("M17_GJS_GI_MAINLOOP: OK");',
]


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
            disk_img = td_path / "silt-m17.img"
            if args.reuse_disk:
                shutil.copy2(args.reuse_disk, disk_img)
            else:
                build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=256)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m17.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M17_RMR", timeout=60)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M17_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M17_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M17_UPG", timeout=1800)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M17_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M17_UPD", timeout=180)
                    inst_out = run_cmd(q, "/bin/pkg install -y gjs", "M17_INST", timeout=2400)
                    assert "committed" in inst_out, inst_out
                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M17_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                # Test 1: Pure JS + SpiderMonkey 140 + ICU Intl
                out1 = run_cmd(
                    q,
                    "/bin/gjs -c \"print('M17_GJS_INTL:', 6*7, new Intl.NumberFormat('en-US').format(1234567))\"",
                    "M17_INTL",
                    timeout=120,
                )
                assert "M17_GJS_INTL: 42 1,234,567" in out1, out1

                # Test 2: GObject Introspection + GLib.MainLoop + GObject.registerClass + Gio
                run_cmd(q, "mkdir -p /var/lib/shell && rm -f /var/lib/shell/m17.mjs", "M17_PREP", timeout=30)
                for idx, line in enumerate(GI_TEST_JS):
                    cmd_str = f"printf '%s\\n' '{line}' >> /var/lib/shell/m17.mjs"
                    assert len(cmd_str) < 105, f"line too long ({len(cmd_str)}): {cmd_str}"
                    run_cmd(q, cmd_str, f"M17_JS_{idx}", timeout=30)
                out2 = run_cmd(q, "/bin/gjs -m /var/lib/shell/m17.mjs", "M17_GI", timeout=180)
                assert "M17_GJS_GI_MAINLOOP: OK" in out2, out2

                # Test 3: /bin/pkg verify on M17 packages
                for pkg_name, tag in (
                    ("icu", "M17_V1"),
                    ("gobject-introspection", "M17_V2"),
                    ("mozjs140", "M17_V3"),
                    ("gjs", "M17_V4"),
                ):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", tag, timeout=1200)
                    assert "OK" in vout, vout

                print("[m17] ICU 78.3 + GObject Introspection + SpiderMonkey 140 + GJS 1.90.2 PASSED")
            except Exception:
                log_p = td_path / "m17.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m17.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
