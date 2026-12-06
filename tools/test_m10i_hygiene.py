#!/usr/bin/env python3
"""Verify M10i config-file preservation (.pkgnew/.pkgsave), real statfs/df, pre-flight disk check, and clean --all."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession, build_48mib_disk
from test_m10c_pkg import build_spkg


def start_http_server(root: Path):
    handler = partial(SimpleHTTPRequestHandler, directory=str(root))
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, port


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    args = ap.parse_args()

    key_path = args.silt_source / "tests/pkg/dev-signing-key.pem"
    mkpkg = args.silt_source / "tools/mkpkg.py"

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        srv_root = td_path / "srv"
        v1_dir = srv_root / "v1"
        v2_dir = srv_root / "v2"
        v1_dir.mkdir(parents=True)
        v2_dir.mkdir(parents=True)

        # v1: cfgdemo 1.0.0 (with /etc/conf.d/demo.conf) + cleanpkg 1.0.0 (unmodified config)
        c1 = td_path / "c1"
        (c1 / "etc/conf.d").mkdir(parents=True)
        (c1 / "etc/conf.d/demo.conf").write_text("mode=v1\n", encoding="utf-8")
        build_spkg(
            args.silt_source, key_path,
            {"name": "cfgdemo", "version": "1.0.0", "release": 1, "summary": "Config demo", "license": "MIT"},
            c1, v1_dir / "cfgdemo-1.0.0-1.spkg",
        )
        u1 = td_path / "u1"
        (u1 / "etc/conf.d").mkdir(parents=True)
        (u1 / "etc/conf.d/clean.conf").write_text("clean=v1\n", encoding="utf-8")
        build_spkg(
            args.silt_source, key_path,
            {"name": "cleanpkg", "version": "1.0.0", "release": 1, "summary": "Clean config", "license": "MIT"},
            u1, v1_dir / "cleanpkg-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v1_dir), "--key", str(key_path)], check=True)

        # v2: cfgdemo 2.0.0 + cleanpkg 2.0.0 + hugepkg 1.0.0 (25 MiB uncompressed -> exceeds 48 MiB * 2 check)
        c2 = td_path / "c2"
        (c2 / "etc/conf.d").mkdir(parents=True)
        (c2 / "etc/conf.d/demo.conf").write_text("mode=v2\n", encoding="utf-8")
        build_spkg(
            args.silt_source, key_path,
            {"name": "cfgdemo", "version": "2.0.0", "release": 1, "summary": "Config demo v2", "license": "MIT"},
            c2, v2_dir / "cfgdemo-2.0.0-1.spkg",
        )
        u2 = td_path / "u2"
        (u2 / "etc/conf.d").mkdir(parents=True)
        (u2 / "etc/conf.d/clean.conf").write_text("clean=v2\n", encoding="utf-8")
        build_spkg(
            args.silt_source, key_path,
            {"name": "cleanpkg", "version": "2.0.0", "release": 1, "summary": "Clean config v2", "license": "MIT"},
            u2, v2_dir / "cleanpkg-2.0.0-1.spkg",
        )
        huge = td_path / "huge"
        (huge / "usr/share/huge").mkdir(parents=True)
        # 25 MiB of zeros compresses tiny in .spkg, triggers pre-flight 2 * 25 MiB = 50 MiB > ~36 MiB free
        (huge / "usr/share/huge/blob.bin").write_bytes(b"\x00" * (25 * 1024 * 1024))
        build_spkg(
            args.silt_source, key_path,
            {"name": "hugepkg", "version": "1.0.0", "release": 1, "summary": "Oversized pkg", "license": "MIT"},
            huge, v2_dir / "hugepkg-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v2_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(srv_root)
        try:
            disk_img = td_path / "silt-m10i.img"
            build_48mib_disk(args.silt_source, args.neva_source, args.silt_build, disk_img)

            q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                                pick_free_port(), td_path / "m10i.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot did not reach shell prompt")

                # 1. Real statfs via pkg clean (> 30 MiB available on 48 MiB NevFS, not hardcoded 8 MiB)
                out = run_cmd(q, "/bin/pkg clean", "M10I_STATFS", timeout=20)
                m = re.search(r";\s*([0-9]+(?:\.[0-9]+)?)\s+MiB available\)", out)
                assert m and float(m.group(1)) > 30.0, f"expected >30 MiB available from real statfs, got:\n{out}"

                # 2. Install v1 packages
                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v1", "M10I_REPO1", timeout=20)
                run_cmd(q, "/bin/pkg update", "M10I_UPD1", timeout=30)
                run_cmd(q, "/bin/pkg install -y cfgdemo cleanpkg", "M10I_INST1", timeout=30)

                # Locally modify /etc/conf.d/demo.conf (leave clean.conf untouched)
                run_cmd(q, "echo 'mode=user_edited' > /etc/conf.d/demo.conf", "M10I_EDIT", timeout=15)

                out = run_cmd(q, "/bin/pkg verify cfgdemo", "M10I_VER", timeout=15)
                assert "CONFIG_MODIFIED /etc/conf.d/demo.conf" in out, out

                # 3. Upgrade to v2: demo.conf preserved + demo.conf.pkgnew created; clean.conf updated in place
                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v2", "M10I_REPO2", timeout=20)
                run_cmd(q, "/bin/pkg update", "M10I_UPD2", timeout=30)
                out = run_cmd(q, "/bin/pkg upgrade -y cfgdemo cleanpkg", "M10I_UPG", timeout=30)
                assert "warning: /etc/conf.d/demo.conf saved as /etc/conf.d/demo.conf.pkgnew" in out, out

                out = run_cmd(q, "cat /etc/conf.d/demo.conf", "M10I_CAT_LIVE", timeout=15)
                assert "mode=user_edited" in out, out
                out = run_cmd(q, "cat /etc/conf.d/demo.conf.pkgnew", "M10I_CAT_NEW", timeout=15)
                assert "mode=v2" in out, out

                out = run_cmd(q, "cat /etc/conf.d/clean.conf", "M10I_CAT_CLEAN", timeout=15)
                assert "clean=v2" in out, out
                run_cmd(q, "test ! -e /etc/conf.d/clean.conf.pkgnew", "M10I_NO_CLEAN_NEW", timeout=15)

                # 4. Remove: modified demo.conf saved as .pkgsave; unmodified clean.conf removed cleanly
                out = run_cmd(q, "/bin/pkg remove -y cfgdemo cleanpkg", "M10I_RM", timeout=30)
                assert "warning: /etc/conf.d/demo.conf saved as /etc/conf.d/demo.conf.pkgsave" in out, out

                out = run_cmd(q, "cat /etc/conf.d/demo.conf.pkgsave", "M10I_CAT_SAVE", timeout=15)
                assert "mode=user_edited" in out, out
                run_cmd(q, "test ! -e /etc/conf.d/clean.conf && test ! -e /etc/conf.d/clean.conf.pkgsave",
                        "M10I_CLEAN_GONE", timeout=15)

                # 5. Pre-flight disk-space check rejects hugepkg cleanly
                out = run_cmd(q, "/bin/pkg install -y hugepkg 2>&1 || echo HUGE_REJECTED", "M10I_HUGE", timeout=45)
                assert "HUGE_REJECTED" in out and "insufficient disk space" in out, out

                # 6. pkg clean and pkg clean --all
                out = run_cmd(q, "/bin/pkg clean", "M10I_CLEAN1", timeout=20)
                assert "available)" in out, out
                out = run_cmd(q, "/bin/pkg clean --all", "M10I_CLEAN_ALL", timeout=20)
                assert "available)" in out, out

                print("[m10i] All Config-File & Disk-Space Hygiene checks PASSED")
            except Exception:
                log_p = td_path / "m10i.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m10i.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
