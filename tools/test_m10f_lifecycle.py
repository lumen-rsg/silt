#!/usr/bin/env python3
"""Verify M10f base-system seeding, install_reason tracking, autoremove, clean, and history info."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession, build_48mib_disk
from test_m10c_pkg import build_spkg, compile_demo_hello


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--silt-source", default="/home/cv2/CLionProjects/silt-os")
    parser.add_argument("--neva-source", default="/home/cv2/CLionProjects/neva-microkernel")
    parser.add_argument("--silt-build", default="/home/cv2/CLionProjects/silt-os/build")
    parser.add_argument("--kernel", default="/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf")
    args = parser.parse_args()

    silt_src = Path(args.silt_source)
    neva_src = Path(args.neva_source)
    silt_bld = Path(args.silt_build)
    kernel = Path(args.kernel)
    key_path = silt_src / "tests/pkg/dev-signing-key.pem"
    mkpkg = silt_src / "tools/mkpkg.py"

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        srv_root = td_path / "srv"
        v1_dir = srv_root / "v1"
        v1_dir.mkdir(parents=True)

        libdemo_root = td_path / "libdemo_root"
        (libdemo_root / "usr/share/demo").mkdir(parents=True)
        (libdemo_root / "usr/share/demo/libdemo.txt").write_text("LIBDEMO_M10F_OK\n", encoding="utf-8")
        build_spkg(
            silt_src, key_path,
            {"name": "libdemo", "version": "1.0.0", "release": 1, "summary": "Demo dep", "license": "MIT",
             "provides": ["libdemo"], "requires": ["silt-musl"]},
            libdemo_root, v1_dir / "libdemo-1.0.0-1.spkg",
        )

        app_root = td_path / "app_root"
        (app_root / "bin").mkdir(parents=True)
        compile_demo_hello(silt_src, silt_bld, neva_src, "DEMO_HELLO_M10F", app_root / "bin/demo-hello")
        os.chmod(app_root / "bin/demo-hello", 0o755)
        build_spkg(
            silt_src, key_path,
            {"name": "demo-app", "version": "1.0.0", "release": 1, "summary": "Demo app", "license": "MIT",
             "provides": ["demo-app"], "requires": ["silt-musl", "libdemo >= 1.0.0"]},
            app_root, v1_dir / "demo-app-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v1_dir), "--key", str(key_path)], check=True)

        handler = partial(SimpleHTTPRequestHandler, directory=str(srv_root))
        httpd = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        http_port = httpd.server_address[1]
        t = threading.Thread(target=httpd.serve_forever, daemon=True)
        t.start()

        try:
            disk_img = td_path / "silt-m10f.img"
            build_48mib_disk(silt_src, neva_src, silt_bld, disk_img)

            q = DiskQemuSession(neva_src / "tools", kernel, disk_img, 4, pick_free_port(), td_path / "boot1.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot 1 did not reach shell prompt")

                # 1. Base packages seeded and protected
                out = run_cmd(q, "/bin/pkg list", "M10F_LIST", timeout=20)
                assert "silt-musl" in out and "[base]" in out, out

                out = run_cmd(q, "/bin/pkg remove -y silt-musl 2>&1 || echo BASE_PROTECTED", "M10F_BASE_RM", timeout=20)
                assert "BASE_PROTECTED" in out and "protected base package" in out, out

                # 2. Remote install demo-app -> pulls libdemo as dep, demo-app as explicit
                out = run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v1", "M10F_REPO", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update", "M10F_UPD", timeout=30)
                assert "Updated 'main': 2 package(s)." in out, out

                out = run_cmd(q, "/bin/pkg install -y demo-app", "M10F_INST", timeout=45)
                assert "committed (2 package(s))" in out, out
                tx_inst = None
                for line in out.splitlines():
                    if "Transaction " in line:
                        tx_inst = line.split()[1]
                assert tx_inst is not None, out

                # 3. Check install_reason in pkg info
                out = run_cmd(q, "/bin/pkg info libdemo", "M10F_INFO_DEP", timeout=20)
                assert "Reason      : dep" in out, out

                out = run_cmd(q, "/bin/pkg info demo-app", "M10F_INFO_EXP", timeout=20)
                assert "Reason      : explicit" in out, out

                # 4. Check pkg history info <tx_id>
                out = run_cmd(q, f"/bin/pkg history info {tx_inst}", "M10F_HIST_INFO", timeout=20)
                assert "INSTALL" in out and "/bin/demo-hello" in out and "/usr/share/demo/libdemo.txt" in out, out

                # 5. Check pkg clean
                out = run_cmd(q, "/bin/pkg clean", "M10F_CLEAN", timeout=20)
                assert "Cleaned 2 cached file(s)" in out, out

                # 6. Remove demo-app, then autoremove orphaned libdemo
                out = run_cmd(q, "/bin/pkg remove -y demo-app", "M10F_RM_APP", timeout=30)
                assert "committed" in out, out

                out = run_cmd(q, "/bin/pkg autoremove -y", "M10F_AUTO1", timeout=30)
                assert "autoremoved 1 package(s)" in out, out

                out = run_cmd(q, "/bin/pkg info libdemo 2>&1 || echo LIBDEMO_GONE", "M10F_CHECK_GONE", timeout=20)
                assert "LIBDEMO_GONE" in out, out

                out = run_cmd(q, "/bin/pkg autoremove -y", "M10F_AUTO2", timeout=20)
                assert "Nothing to autoremove." in out, out
            except Exception:
                boot1_log = td_path / "boot1.log"
                if boot1_log.exists():
                    lines = boot1_log.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== boot1.log (last 100 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-100:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("M10f lifecycle verification: PASS")


if __name__ == "__main__":
    main()
