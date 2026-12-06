#!/usr/bin/env python3
"""Verify M10d remote HTTP repository sync, signature check, and remote install/upgrade in SMP4 QEMU."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import shutil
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
        v2_dir = srv_root / "v2"
        bad_dir = srv_root / "bad"
        v1_dir.mkdir(parents=True)
        v2_dir.mkdir(parents=True)
        bad_dir.mkdir(parents=True)

        # Build libdemo-1.0.0-1.spkg
        libdemo_root = td_path / "libdemo_root"
        (libdemo_root / "usr/share/demo").mkdir(parents=True)
        (libdemo_root / "usr/share/demo/libdemo.txt").write_text("LIBDEMO_REMOTE_OK\n", encoding="utf-8")
        build_spkg(
            silt_src, key_path,
            {
                "name": "libdemo",
                "version": "1.0.0",
                "release": 1,
                "summary": "Demo shared data package",
                "license": "MIT",
                "provides": ["libdemo"],
                "requires": [],
            },
            libdemo_root,
            v1_dir / "libdemo-1.0.0-1.spkg",
        )
        shutil.copy2(v1_dir / "libdemo-1.0.0-1.spkg", v2_dir / "libdemo-1.0.0-1.spkg")

        # Build demo-app-1.0.0-1.spkg
        app1_root = td_path / "app1_root"
        (app1_root / "bin").mkdir(parents=True)
        compile_demo_hello(silt_src, silt_bld, neva_src, "DEMO_HELLO_V1", app1_root / "bin/demo-hello")
        os.chmod(app1_root / "bin/demo-hello", 0o755)
        build_spkg(
            silt_src, key_path,
            {
                "name": "demo-app",
                "version": "1.0.0",
                "release": 1,
                "summary": "Demo application",
                "license": "MIT",
                "provides": ["demo-app"],
                "requires": ["libdemo >= 1.0.0"],
            },
            app1_root,
            v1_dir / "demo-app-1.0.0-1.spkg",
        )

        # Build demo-app-2.0.0-1.spkg
        app2_root = td_path / "app2_root"
        (app2_root / "bin").mkdir(parents=True)
        compile_demo_hello(silt_src, silt_bld, neva_src, "DEMO_HELLO_V2", app2_root / "bin/demo-hello")
        os.chmod(app2_root / "bin/demo-hello", 0o755)
        build_spkg(
            silt_src, key_path,
            {
                "name": "demo-app",
                "version": "2.0.0",
                "release": 1,
                "summary": "Demo application v2",
                "license": "MIT",
                "provides": ["demo-app"],
                "requires": ["libdemo >= 1.0.0"],
            },
            app2_root,
            v2_dir / "demo-app-2.0.0-1.spkg",
        )

        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v1_dir), "--key", str(key_path)], check=True)
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v2_dir), "--key", str(key_path)], check=True)

        # Create /bad with tampered index.json.sig
        shutil.copy2(v1_dir / "index.json", bad_dir / "index.json")
        bad_sig = bytearray((v1_dir / "index.json.sig").read_bytes())
        bad_sig[0] ^= 0xFF
        (bad_dir / "index.json.sig").write_bytes(bytes(bad_sig))

        # Start local HTTP server reachable from QEMU guest at 10.0.2.2:<http_port>
        handler = partial(SimpleHTTPRequestHandler, directory=str(srv_root))
        httpd = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        http_port = httpd.server_address[1]
        t = threading.Thread(target=httpd.serve_forever, daemon=True)
        t.start()

        try:
            disk_img = td_path / "silt-m10d.img"
            build_48mib_disk(silt_src, neva_src, silt_bld, disk_img)

            # Boot 1: bad sig rejection, v1 sync + remote dep install, v2 sync + upgrade, undo, re-upgrade
            q = DiskQemuSession(neva_src / "tools", kernel, disk_img, 4, pick_free_port(), td_path / "boot1.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot 1 did not reach shell prompt")

                # Override 'main' to /bad and verify tampered index.json.sig is rejected
                out = run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/bad", "M10D_REPO_BAD", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update 2>&1 || echo BAD_INDEX_REJECTED", "M10D_UPD_BAD", timeout=30)
                assert "BAD_INDEX_REJECTED" in out and "signature verification failed" in out, out

                # Point 'main' to /v1 and sync
                out = run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v1", "M10D_REPO_V1", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update", "M10D_UPD_V1", timeout=30)
                assert "Updated 'main': 2 package(s)." in out, out

                out = run_cmd(q, "/bin/pkg search demo", "M10D_SEARCH", timeout=20)
                assert "demo-app-1.0.0-1" in out and "libdemo-1.0.0-1" in out, out

                # Remote install demo-app -> solver pulls libdemo + demo-app over HTTP
                out = run_cmd(q, "/bin/pkg install -y demo-app", "M10D_INST", timeout=45)
                assert "committed (2 package(s))" in out, out

                out = run_cmd(q, "/bin/demo-hello", "M10D_V1", timeout=20)
                assert "DEMO_HELLO_V1" in out, out

                # Switch 'main' to /v2, update, and upgrade
                out = run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v2", "M10D_REPO_V2", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update", "M10D_UPD_V2", timeout=30)
                assert "Updated 'main': 2 package(s)." in out, out

                out = run_cmd(q, "/bin/pkg upgrade -y", "M10D_UPG", timeout=45)
                assert "committed" in out, out
                tx_upg = None
                for line in out.splitlines():
                    if "Transaction " in line:
                        tx_upg = line.split()[1]
                assert tx_upg is not None, out

                out = run_cmd(q, "/bin/demo-hello", "M10D_V2", timeout=20)
                assert "DEMO_HELLO_V2" in out, out

                # Undo upgrade -> v1, then re-upgrade -> v2
                out = run_cmd(q, f"/bin/pkg history undo -y {tx_upg}", "M10D_UNDO", timeout=30)
                assert "undone" in out, out
                out = run_cmd(q, "/bin/demo-hello", "M10D_UNDO_V1", timeout=20)
                assert "DEMO_HELLO_V1" in out, out

                out = run_cmd(q, "/bin/pkg upgrade -y demo-app", "M10D_REUPG", timeout=45)
                assert "committed" in out, out

                run_cmd(q, "sync", "M10D_SYNC", timeout=20)
            except Exception:
                boot1_log = td_path / "boot1.log"
                if boot1_log.exists():
                    lines = boot1_log.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== boot1.log (last 100 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-100:]), file=sys.stderr)
                raise
            finally:
                q.kill()

            # Boot 2: verify persistence of upgraded package and repo config across reboot
            q2 = DiskQemuSession(neva_src / "tools", kernel, disk_img, 4, pick_free_port(), td_path / "boot2.log")
            q2.start()
            try:
                if not q2.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot 2 did not reach shell prompt")

                out = run_cmd(q2, "/bin/demo-hello", "M10D_B2_V2", timeout=20)
                assert "DEMO_HELLO_V2" in out, out

                out = run_cmd(q2, "/bin/pkg verify", "M10D_B2_VER", timeout=20)
                assert "OK demo-app-2.0.0-1" in out and "OK libdemo-1.0.0-1" in out, out

                out = run_cmd(q2, "/bin/pkg repo list", "M10D_B2_REPO", timeout=20)
                assert f"http://10.0.2.2:{http_port}/v2" in out, out
            except Exception:
                boot2_log = td_path / "boot2.log"
                if boot2_log.exists():
                    lines = boot2_log.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== boot2.log (last 100 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-100:]), file=sys.stderr)
                raise
            finally:
                q2.kill()
        finally:
            httpd.shutdown()

    print("M10d remote repository verification: PASS")


if __name__ == "__main__":
    main()
