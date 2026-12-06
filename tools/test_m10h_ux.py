#!/usr/bin/env python3
"""Verify M10h transaction UX, dry-run, interactive prompt, progress, check-update, multi-remove, and --json."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession, build_48mib_disk
from test_m10c_pkg import build_spkg, compile_demo_hello


def start_http_server(root: Path):
    handler = partial(SimpleHTTPRequestHandler, directory=str(root))
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, port


def extract_json(out: str, marker: str):
    """Extract JSON payload printed between the echoed command line and the marker line."""
    lines = out.splitlines()
    # Find first line starting with '[' or '{'
    body_lines = []
    started = False
    for line in lines:
        s = line.strip()
        if not started and (s.startswith("{") or s.startswith("[")):
            started = True
        if started:
            if marker in s:
                break
            body_lines.append(line)
    raw = "\n".join(body_lines).strip()
    assert raw, f"no JSON found before {marker} in:\n{out}"
    return json.loads(raw)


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

        # Build v1 packages (libdemo 1.0.0 + demo-app 1.0.0)
        lib_root = td_path / "lib_root"
        (lib_root / "usr/share/demo").mkdir(parents=True)
        (lib_root / "usr/share/demo/libdemo.txt").write_text("LIBDEMO_UX_V1\n", encoding="utf-8")
        build_spkg(
            args.silt_source, key_path,
            {"name": "libdemo", "version": "1.0.0", "release": 1, "summary": "Demo lib", "license": "MIT",
             "provides": ["libdemo"], "requires": []},
            lib_root, v1_dir / "libdemo-1.0.0-1.spkg",
        )
        app1_root = td_path / "app1_root"
        (app1_root / "bin").mkdir(parents=True)
        compile_demo_hello(args.silt_source, args.silt_build, args.neva_source, "DEMO_UX_V1", app1_root / "bin/demo-hello")
        os.chmod(app1_root / "bin/demo-hello", 0o755)
        build_spkg(
            args.silt_source, key_path,
            {"name": "demo-app", "version": "1.0.0", "release": 1, "summary": "Demo app", "license": "MIT",
             "provides": ["demo-app"], "requires": ["libdemo >= 1.0.0"]},
            app1_root, v1_dir / "demo-app-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v1_dir), "--key", str(key_path)], check=True)

        # Build v2 packages (libdemo 1.0.0 + demo-app 2.0.0)
        (v2_dir / "libdemo-1.0.0-1.spkg").write_bytes((v1_dir / "libdemo-1.0.0-1.spkg").read_bytes())
        app2_root = td_path / "app2_root"
        (app2_root / "bin").mkdir(parents=True)
        compile_demo_hello(args.silt_source, args.silt_build, args.neva_source, "DEMO_UX_V2", app2_root / "bin/demo-hello")
        os.chmod(app2_root / "bin/demo-hello", 0o755)
        build_spkg(
            args.silt_source, key_path,
            {"name": "demo-app", "version": "2.0.0", "release": 1, "summary": "Demo app v2", "license": "MIT",
             "provides": ["demo-app"], "requires": ["libdemo >= 1.0.0"]},
            app2_root, v2_dir / "demo-app-2.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v2_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(srv_root)
        try:
            disk_img = td_path / "silt-m10h.img"
            build_48mib_disk(args.silt_source, args.neva_source, args.silt_build, disk_img)

            q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                                pick_free_port(), td_path / "m10h.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot did not reach shell prompt")

                # 1. Repo setup + update + --json repo list
                out = run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v1", "M10H_REPO", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update", "M10H_UPD1", timeout=30)
                assert "Updated 'main': 2 package(s)." in out, out

                out = run_cmd(q, "/bin/pkg --json repo list", "M10H_J_REPO", timeout=15)
                repos_j = extract_json(out, "M10H_J_REPO")
                assert any(r["name"] == "main" and r["synced_at"] > 0 for r in repos_j), repos_j

                # 2. --dry-run (text & JSON) does not install
                out = run_cmd(q, "/bin/pkg install --dry-run demo-app", "M10H_DRY_TXT", timeout=20)
                assert "Installing:" in out and "Transaction Summary: Install 2" in out and "Dry run complete" in out, out

                out = run_cmd(q, "/bin/pkg install --dry-run --json demo-app", "M10H_DRY_JSON", timeout=20)
                dry_j = extract_json(out, "M10H_DRY_JSON")
                assert dry_j["dry_run"] is True and dry_j["install"] == 2 and len(dry_j["steps"]) == 2, dry_j

                out = run_cmd(q, "/bin/pkg info demo-app", "M10H_STILL_AVAIL", timeout=15)
                assert "Status      : available" in out, out

                # 3. Interactive confirmation: abort with 'n', then confirm with 'y'
                out = run_cmd(q, "echo n | /bin/pkg install demo-app", "M10H_ABORT", expected_rc=1, timeout=20)
                assert "Proceed with transaction? [y/N]" in out and "Transaction aborted." in out, out

                out = run_cmd(q, "echo y | /bin/pkg install demo-app", "M10H_CONFIRM", timeout=45)
                assert "Proceed with transaction? [y/N]" in out, out
                assert "Downloading" in out and "committed (2 package(s))" in out, out

                out = run_cmd(q, "/bin/demo-hello", "M10H_HELLO1", timeout=15)
                assert "DEMO_UX_V1" in out, out

                # 4. --json list, info, search, history + human-readable Size in info
                out = run_cmd(q, "/bin/pkg info demo-app", "M10H_INFO_SZ", timeout=15)
                assert "Size        :" in out and "file(s))" in out, out

                list_j = extract_json(run_cmd(q, "/bin/pkg --json list", "M10H_J_LIST", timeout=15), "M10H_J_LIST")
                assert any(p["name"] == "demo-app" and p["version"] == "1.0.0" for p in list_j), list_j

                info_j = extract_json(run_cmd(q, "/bin/pkg --json info demo-app", "M10H_J_INFO", timeout=15), "M10H_J_INFO")
                assert info_j["name"] == "demo-app" and info_j["size_bytes"] > 0, info_j

                search_j = extract_json(run_cmd(q, "/bin/pkg --json search demo", "M10H_J_SEARCH", timeout=15), "M10H_J_SEARCH")
                assert len(search_j) >= 2, search_j

                hist_j = extract_json(run_cmd(q, "/bin/pkg --json history", "M10H_J_HIST", timeout=15), "M10H_J_HIST")
                assert len(hist_j) >= 1 and hist_j[0]["op"] == "install", hist_j

                # 5. check-update against v2 + upgrade -y
                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}/v2", "M10H_REPO2", timeout=20)
                run_cmd(q, "/bin/pkg update", "M10H_UPD2", timeout=30)

                out = run_cmd(q, "/bin/pkg check-update", "M10H_CHK", timeout=20)
                assert "demo-app" in out and "1.0.0-1" in out and "2.0.0-1" in out, out

                chk_j = extract_json(run_cmd(q, "/bin/pkg --json check-update", "M10H_J_CHK", timeout=20), "M10H_J_CHK")
                assert len(chk_j) == 1 and chk_j[0]["name"] == "demo-app" and chk_j[0]["available"] == "2.0.0-1", chk_j

                out = run_cmd(q, "/bin/pkg upgrade -y", "M10H_UPG", timeout=45)
                assert "Downloading" in out and "committed (1 package(s))" in out, out

                out = run_cmd(q, "/bin/pkg check-update", "M10H_CHK2", timeout=20)
                assert "All packages are up to date." in out, out

                # 6. Multi-package remove --dry-run + -y
                out = run_cmd(q, "/bin/pkg remove --dry-run demo-app libdemo", "M10H_RM_DRY", timeout=20)
                assert "Removing:" in out and "Remove 2" in out and "Dry run complete" in out, out

                out = run_cmd(q, "/bin/pkg remove -y demo-app libdemo", "M10H_RM", timeout=30)
                assert "committed (removed 2 package(s))" in out, out

                print("[m10h] All Transaction UX & Ergonomics checks PASSED")
            except Exception:
                log_p = td_path / "m10h.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m10h.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
