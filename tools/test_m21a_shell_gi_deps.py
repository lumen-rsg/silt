#!/usr/bin/env python3
"""Verify M21a: 5 GNOME Shell standalone GI client libraries & typelibs on SMP4 QEMU."""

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


M21A_PKGS = [
    ("accountsservice", "23.13.9"),
    ("upower", "1.91.0"),
    ("geoclue2", "2.8.0"),
    ("gdm", "48.0"),
    ("ibus", "1.5.32"),
]

M21A_TYPELIBS_JS = [
    'import gi from "gi";',
    'gi.require("AccountsService", "1.0");',
    'gi.require("UPowerGlib", "1.0");',
    'gi.require("Geoclue", "2.0");',
    'gi.require("Gdm", "1.0");',
    'gi.require("IBus", "1.0");',
    'const {default: Acct} = await import("gi://AccountsService");',
    'const {default: UP} = await import("gi://UPowerGlib");',
    'const {default: Geo} = await import("gi://Geoclue");',
    'const {default: Gdm} = await import("gi://Gdm");',
    'const {default: IBus} = await import("gi://IBus");',
    'if (!Acct.UserManager || !Acct.User) throw new Error("act");',
    'const ud = new UP.Device();',
    'if (!UP.Client || !ud || UP.DeviceKind.BATTERY < 1)',
    '  throw new Error("upower");',
    'if (!Geo.Simple || Geo.AccuracyLevel.CITY < 1)',
    '  throw new Error("geoclue");',
    'if (!Gdm.Client || !Gdm.UserVerifier) throw new Error("gdm");',
    'IBus.init();',
    'const ed = new IBus.EngineDesc({ name: "silt-test" });',
    'if (!IBus.Bus || !ed) throw new Error("ibus");',
    'print("M21A_GI_ALL: OK");',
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
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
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
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m21a.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=256)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m21a.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M21A_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M21A_UPD", timeout=180)
                pkg_list = " ".join(p for p, _ in M21A_PKGS)
                inst_out = run_cmd(q, f"/bin/pkg install -y gjs {pkg_list}", "M21A_INST", timeout=1800)
                assert "committed" in inst_out, inst_out

                _write_lines(q, "/tmp/m.mjs", M21A_TYPELIBS_JS, "M21A_JS")
                gi_out = run_cmd(q, "/bin/gjs -m /tmp/m.mjs", "M21A_GJS", timeout=180)
                assert "M21A_GI_ALL: OK" in gi_out, gi_out
                run_cmd(q, "rm -f /tmp/m.mjs", "M21A_CLEAN", timeout=30)

                for pkg, ver in M21A_PKGS:
                    vout = run_cmd(q, f"/bin/pkg verify {pkg}", f"M21A_V_{pkg}", timeout=60)
                    assert f"OK {pkg}-{ver}" in vout, vout
            except Exception:
                log_p = td_path / "m21a.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m21a.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("[m21a] 5 standalone GNOME Shell GI deps + typelibs (SMP4) PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
