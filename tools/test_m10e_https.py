#!/usr/bin/env python3
"""Verify M10e HTTPS/TLS repository sync and remote package install in SMP4 QEMU."""

from __future__ import annotations

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession
from test_m10c_pkg import build_spkg, compile_demo_hello


def gen_tls_certs(cert_dir: Path) -> tuple[Path, Path, Path, Path, Path]:
    ca_key = cert_dir / "ca.key"
    ca_crt = cert_dir / "ca.crt"
    srv_key = cert_dir / "srv.key"
    srv_csr = cert_dir / "srv.csr"
    srv_crt = cert_dir / "srv.crt"
    ext_cfg = cert_dir / "ext.cnf"
    bad_key = cert_dir / "bad.key"
    bad_crt = cert_dir / "bad.crt"

    subprocess.run(["openssl", "genrsa", "-out", str(ca_key), "2048"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(
        ["openssl", "req", "-x509", "-new", "-nodes", "-key", str(ca_key), "-sha256", "-days", "30",
         "-subj", "/CN=Silt Test Root CA", "-out", str(ca_crt)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    ext_cfg.write_text("subjectAltName = IP:10.0.2.2\n", encoding="utf-8")
    subprocess.run(["openssl", "genrsa", "-out", str(srv_key), "2048"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(
        ["openssl", "req", "-new", "-key", str(srv_key), "-subj", "/CN=10.0.2.2", "-out", str(srv_csr)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    subprocess.run(
        ["openssl", "x509", "-req", "-in", str(srv_csr), "-CA", str(ca_crt), "-CAkey", str(ca_key),
         "-CAcreateserial", "-out", str(srv_crt), "-days", "30", "-sha256", "-extfile", str(ext_cfg)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(bad_key),
         "-out", str(bad_crt), "-days", "30", "-subj", "/CN=10.0.2.2",
         "-addext", "subjectAltName=IP:10.0.2.2"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    return ca_crt, srv_crt, srv_key, bad_crt, bad_key


def build_https_test_disk(silt_source: Path, neva_source: Path, silt_build: Path,
                          extra_ca_crt: Path, out_img: Path) -> None:
    manifest = json.loads((silt_source / "rootfs/manifest.json").read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        staging = td_path / "staging"
        shutil.copytree(silt_source / "rootfs", staging)
        ca_bundle = staging / "etc/ssl/certs/ca-certificates.crt"
        ca_bundle.write_text(
            ca_bundle.read_text(encoding="utf-8") + "\n" + extra_ca_crt.read_text(encoding="utf-8"),
            encoding="utf-8",
        )
        mpath = td_path / "manifest.json"
        mpath.write_text(json.dumps(manifest), encoding="utf-8")

        cmd = [
            sys.executable,
            str(silt_source / "tools/build_rootfs.py"),
            "--formatter", str(neva_source / "tools/mknevfs.py"),
            "--manifest", str(mpath),
            "--staging", str(staging),
            "--output", str(out_img),
            "--size-mib", "48",
        ]
        skip_dirs = {"sdk", "ports-build", "ports-work", "ports-stage", "ports-sysroot", "ports-repo", "ports-src"}

        def is_fresh(path: Path) -> bool:
            if not path.is_file():
                return False
            parts = path.relative_to(silt_build).parts
            return not any(part in skip_dirs or part.endswith("-frozen") for part in parts)

        def find_artifact(target: str, preferred_roots: tuple[Path, ...]) -> Path | None:
            for root in preferred_roots:
                if not root.is_dir():
                    continue
                hits = sorted(m for m in root.rglob(target) if is_fresh(m))
                if hits:
                    return hits[0]
            hits = sorted(m for m in silt_build.rglob(target) if is_fresh(m))
            return hits[0] if hits else None

        app_roots = (silt_build / "apps", silt_build / "ports", silt_build / "tests/apps")
        for name in sorted(manifest["applications"]):
            if name == "dash":
                elf = silt_build / "ports/dash/dash.elf"
            elif name == "nsh":
                elf = silt_build / "apps/nsh/shell.elf"
            elif name == "weston":
                elf = silt_build / "ports/weston/weston.elf"
            elif name in ("ssh", "sshd", "ssh-keygen", "sshd-auth", "sshd-session"):
                elf = silt_build / f"ports/openssh/{name}.elf"
            elif name == "coreutils":
                elf = silt_build / "ports/coreutils/coreutils.elf"
            elif name == "fileutils":
                elf = silt_build / "apps/fileutils/fileutils.elf"
            elif name.startswith("check-"):
                elf = silt_build / f"tests/apps/{name}.elf"
            else:
                elf = silt_build / f"apps/{name}/{name}.elf"
            if not elf.is_file():
                found = find_artifact(f"{name}.elf", app_roots) or find_artifact(name, app_roots)
                if found is None:
                    raise FileNotFoundError(f"missing app {name}")
                elf = found
            cmd.extend(["--app", name, str(elf)])
        lib_roots = (silt_build / "ldso", silt_build / "ports", silt_build / "tests/apps")
        for lib in sorted(manifest["libraries"]):
            so = find_artifact(lib, lib_roots)
            if so is None:
                raise FileNotFoundError(f"missing lib {lib}")
            cmd.extend(["--lib", lib, str(so)])
        subprocess.run(cmd, check=True)


def start_https_server(directory: Path, certfile: Path, keyfile: Path) -> tuple[ThreadingHTTPServer, int]:
    handler = partial(SimpleHTTPRequestHandler, directory=str(directory))
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    sctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    sctx.load_cert_chain(certfile=str(certfile), keyfile=str(keyfile))
    httpd.socket = sctx.wrap_socket(httpd.socket, server_side=True)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, port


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
        cert_dir = td_path / "certs"
        cert_dir.mkdir()
        ca_crt, srv_crt, srv_key, bad_crt, bad_key = gen_tls_certs(cert_dir)

        srv_root = td_path / "srv"
        v1_dir = srv_root / "v1"
        v1_dir.mkdir(parents=True)

        libdemo_root = td_path / "libdemo_root"
        (libdemo_root / "usr/share/demo").mkdir(parents=True)
        (libdemo_root / "usr/share/demo/libdemo.txt").write_text("LIBDEMO_HTTPS_OK\n", encoding="utf-8")
        build_spkg(
            silt_src, key_path,
            {"name": "libdemo", "version": "1.0.0", "release": 1, "summary": "Demo lib", "license": "MIT",
             "provides": ["libdemo"], "requires": []},
            libdemo_root, v1_dir / "libdemo-1.0.0-1.spkg",
        )

        app1_root = td_path / "app1_root"
        (app1_root / "bin").mkdir(parents=True)
        compile_demo_hello(silt_src, silt_bld, neva_src, "DEMO_HELLO_HTTPS_V1", app1_root / "bin/demo-hello")
        os.chmod(app1_root / "bin/demo-hello", 0o755)
        build_spkg(
            silt_src, key_path,
            {"name": "demo-app", "version": "1.0.0", "release": 1, "summary": "Demo app", "license": "MIT",
             "provides": ["demo-app"], "requires": ["libdemo >= 1.0.0"]},
            app1_root, v1_dir / "demo-app-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v1_dir), "--key", str(key_path)], check=True)

        good_httpd, good_port = start_https_server(srv_root, srv_crt, srv_key)
        bad_httpd, bad_port = start_https_server(srv_root, bad_crt, bad_key)

        try:
            disk_img = td_path / "silt-m10e.img"
            build_https_test_disk(silt_src, neva_src, silt_bld, ca_crt, disk_img)

            q = DiskQemuSession(neva_src / "tools", kernel, disk_img, 4, pick_free_port(), td_path / "boot1.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot 1 did not reach shell prompt")

                # 1. Untrusted HTTPS certificate must be rejected
                out = run_cmd(q, f"/bin/pkg repo add main https://10.0.2.2:{bad_port}/v1", "M10E_BAD_REPO", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update 2>&1 || echo TLS_BAD_REJECTED", "M10E_UPD_BAD", timeout=30)
                assert "TLS_BAD_REJECTED" in out and "TLS" in out, out

                # 2. Trusted CA-signed HTTPS certificate succeeds
                out = run_cmd(q, f"/bin/pkg repo add main https://10.0.2.2:{good_port}/v1", "M10E_GOOD_REPO", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update", "M10E_UPD_GOOD", timeout=30)
                assert "Updated 'main': 2 package(s)." in out, out

                # 3. Remote dependency-resolved install over HTTPS
                out = run_cmd(q, "/bin/pkg install -y demo-app", "M10E_INST", timeout=45)
                assert "committed (2 package(s))" in out, out

                out = run_cmd(q, "/bin/demo-hello", "M10E_RUN", timeout=20)
                assert "DEMO_HELLO_HTTPS_V1" in out, out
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
            good_httpd.shutdown()
            bad_httpd.shutdown()

    print("M10e HTTPS verification: PASS")


if __name__ == "__main__":
    main()
