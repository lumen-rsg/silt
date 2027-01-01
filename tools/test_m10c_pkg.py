#!/usr/bin/env python3
"""Verify M10c capability-isolated transactional package manager in SMP4 QEMU."""

from __future__ import annotations

import argparse
import base64
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession


def compile_demo_hello(silt_source: Path, silt_build: Path, neva_source: Path,
                       banner: str, out_elf: Path) -> None:
    cc = "/home/cv2/.local/share/toolchains/xpack-aarch64-none-elf-gcc-15.2.1-1.1/bin/aarch64-none-elf-gcc"
    libgcc = "/home/cv2/.local/share/toolchains/xpack-aarch64-none-elf-gcc-15.2.1-1.1/lib/gcc/aarch64-none-elf/15.2.1/libgcc.a"
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        src = td_path / "demo.c"
        obj = td_path / "demo.o"
        src.write_text(
            f'#include <stdio.h>\nint main(void) {{ puts("{banner}"); return 0; }}\n',
            encoding="utf-8",
        )
        cflags = [
            cc, "-march=armv8-a", "-ffreestanding", "-nostdlib", "-fPIE", "-Os",
            "-Wall", "-Wextra", "-Werror", "-std=c2x", "-D_GNU_SOURCE",
            "-nostdinc",
            "-isystem", str(silt_build / "ports/musl/gen_inc"),
            "-isystem", str(silt_source / "vendor/musl-1.2.5/arch/aarch64"),
            "-isystem", str(silt_source / "vendor/musl-1.2.5/arch/generic"),
            "-isystem", str(silt_source / "vendor/musl-1.2.5/include"),
            "-idirafter", "/home/cv2/.local/share/toolchains/xpack-aarch64-none-elf-gcc-15.2.1-1.1/lib/gcc/aarch64-none-elf/15.2.1/include",
            "-c", str(src), "-o", str(obj),
        ]
        subprocess.run(cflags, check=True)
        ldflags = [
            cc, str(obj),
            str(silt_build / "ports/musl/musl_crt0.o"),
            str(silt_build / "ports/musl/silt_musl_start.o"),
            str(silt_build / "ports/musl/libmusl_silt.so.1"),
            str(silt_build / "ldso/ld-silt.so.1"),
            libgcc,
            "-pie", "-nostdlib", "-Wl,-e,_start",
            "-Wl,--dynamic-linker=/lib/ld-silt.so.1",
            "-Wl,-z,relro,-z,now,-z,max-page-size=4096,-z,separate-code",
            "-o", str(out_elf),
        ]
        subprocess.run(ldflags, check=True)


def build_spkg(silt_source: Path, key_path: Path, manifest: dict,
               root_dir: Path, out_spkg: Path) -> None:
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as mf:
        json.dump(manifest, mf)
        mf_path = mf.name
    try:
        subprocess.run(
            [
                sys.executable,
                str(silt_source / "tools/mkpkg.py"),
                "build",
                "--manifest", mf_path,
                "--root", str(root_dir),
                "--key", str(key_path),
                "--out", str(out_spkg),
            ],
            check=True,
        )
    finally:
        os.unlink(mf_path)


def build_test_disk(silt_source: Path, neva_source: Path, silt_build: Path,
                    pkg_dir: Path, out_img: Path) -> None:
    manifest = json.loads((silt_source / "rootfs/manifest.json").read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        staging = td_path / "staging"
        shutil.copytree(silt_source / "rootfs", staging)
        pkgtest_dir = staging / "boot/pkgtest"
        pkgtest_dir.mkdir(parents=True, exist_ok=True)
        for spkg in pkg_dir.glob("*.spkg"):
            shutil.copy2(spkg, pkgtest_dir / spkg.name)
            manifest["required_paths"].append(f"boot/pkgtest/{spkg.name}")
        manifest["required_paths"] = sorted(set(manifest["required_paths"]))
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
            elif name in ("weston",):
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

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        pkg_dir = td_path / "pkgs"
        pkg_dir.mkdir()

        # 1. Build libdemo-1.0.0-1.spkg
        libdemo_root = td_path / "libdemo_root"
        (libdemo_root / "usr/share/demo").mkdir(parents=True)
        (libdemo_root / "usr/share/demo/libdemo.txt").write_text("LIBDEMO_OK\n", encoding="utf-8")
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
            pkg_dir / "libdemo-1.0.0-1.spkg",
        )

        # 2. Build demo-app-1.0.0-1.spkg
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
            pkg_dir / "demo-app-1.0.0-1.spkg",
        )

        # 3. Build demo-app-2.0.0-1.spkg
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
            pkg_dir / "demo-app-2.0.0-1.spkg",
        )

        # 4. Tampered .spkg (flip byte in Ed25519 signature at offset 70)
        bad_bytes = bytearray((pkg_dir / "demo-app-1.0.0-1.spkg").read_bytes())
        bad_bytes[70] ^= 0x55
        (pkg_dir / "demo-bad-1.0.0-1.spkg").write_bytes(bytes(bad_bytes))

        disk_img = td_path / "silt-m10c.img"
        build_test_disk(silt_src, neva_src, silt_bld, pkg_dir, disk_img)

        # Boot 1: capability isolation, signature rejection, dep rejection, install, upgrade, undo
        q = DiskQemuSession(neva_src / "tools", kernel, disk_img, 4, pick_free_port(), td_path / "boot1.log")
        q.start()
        try:
            if not q.read_until(SESSION_PROMPT, timeout=90):
                raise TimeoutError("boot 1 did not reach shell prompt")

            # Shell cannot write directly to /bin or /var/lib/pkg
            out = run_cmd(q, "touch /bin/unpriv_probe 2>&1 || echo SHELL_RO_OK", "M10C_RO", timeout=20)
            assert "SHELL_RO_OK" in out, f"Shell unexpectedly wrote to /bin: {out!r}"

            # Tampered .spkg rejected
            out = run_cmd(q, "/bin/pkg install -y /boot/pkgtest/demo-bad-1.0.0-1.spkg 2>&1 || echo BAD_SIG_REJECTED", "M10C_BADSIG", timeout=30)
            assert "BAD_SIG_REJECTED" in out and "verification failed" in out, f"Tampered pkg not rejected: {out!r}"

            # Missing dep rejected
            out = run_cmd(q, "/bin/pkg install -y /boot/pkgtest/demo-app-1.0.0-1.spkg 2>&1 || echo DEP_REJECTED", "M10C_DEP", timeout=30)
            assert "DEP_REJECTED" in out and "solve failed" in out, f"Missing dep not rejected: {out!r}"

            # Install libdemo + demo-app v1
            out = run_cmd(q, "/bin/pkg install -y /boot/pkgtest/libdemo-1.0.0-1.spkg /boot/pkgtest/demo-app-1.0.0-1.spkg", "M10C_INST", timeout=30)
            assert "committed" in out, f"Install v1 failed: {out!r}"

            out = run_cmd(q, "/bin/demo-hello", "M10C_V1", timeout=20)
            assert "DEMO_HELLO_V1" in out, f"Expected DEMO_HELLO_V1: {out!r}"

            out = run_cmd(q, "/bin/pkg list", "M10C_LIST", timeout=20)
            assert "demo-app" in out and "libdemo" in out, f"pkg list failed: {out!r}"

            out = run_cmd(q, "/bin/pkg info demo-app", "M10C_INFO", timeout=20)
            assert "1.0.0" in out, f"pkg info failed: {out!r}"

            out = run_cmd(q, "/bin/pkg provides /bin/demo-hello", "M10C_PROV", timeout=20)
            assert "demo-app" in out, f"pkg provides failed: {out!r}"

            out = run_cmd(q, "/bin/pkg verify", "M10C_VER1", timeout=20)
            assert "OK demo-app-1.0.0-1" in out and "OK libdemo-1.0.0-1" in out, f"pkg verify failed: {out!r}"

            # Upgrade to v2
            out = run_cmd(q, "/bin/pkg upgrade -y /boot/pkgtest/demo-app-2.0.0-1.spkg", "M10C_UPG", timeout=30)
            assert "committed" in out, f"Upgrade v2 failed: {out!r}"
            tx2 = None
            for line in out.splitlines():
                if "Transaction " in line:
                    tx2 = line.split()[1]
            assert tx2 is not None, f"Could not parse tx id from {out!r}"

            out = run_cmd(q, "/bin/demo-hello", "M10C_V2", timeout=20)
            assert "DEMO_HELLO_V2" in out, f"Expected DEMO_HELLO_V2: {out!r}"

            # Undo upgrade -> back to v1
            out = run_cmd(q, f"/bin/pkg history undo -y {tx2}", "M10C_UNDO", timeout=30)
            assert "undone" in out, f"Undo failed: {out!r}"

            out = run_cmd(q, "/bin/demo-hello", "M10C_UNDO_V1", timeout=20)
            assert "DEMO_HELLO_V1" in out, f"Expected DEMO_HELLO_V1 after undo: {out!r}"

            # Re-upgrade to v2 so it persists across reboot
            out = run_cmd(q, "/bin/pkg upgrade -y /boot/pkgtest/demo-app-2.0.0-1.spkg", "M10C_REUPG", timeout=30)
            assert "committed" in out, f"Re-upgrade v2 failed: {out!r}"

            run_cmd(q, "sync", "M10C_SYNC", timeout=20)
        except Exception:
            boot1_log = td_path / "boot1.log"
            if boot1_log.exists():
                lines = boot1_log.read_text(encoding="utf-8", errors="replace").splitlines()
                print("=== boot1.log (last 100 lines) ===", file=sys.stderr)
                print("\n".join(lines[-100:]), file=sys.stderr)
            raise
        finally:
            q.kill()

        # Boot 2: verify persistence across reboot, reverse-dep protection, clean removal
        q2 = DiskQemuSession(neva_src / "tools", kernel, disk_img, 4, pick_free_port(), td_path / "boot2.log")
        q2.start()
        try:
            if not q2.read_until(SESSION_PROMPT, timeout=90):
                raise TimeoutError("boot 2 did not reach shell prompt")

            out = run_cmd(q2, "/bin/demo-hello", "M10C_B2_V2", timeout=20)
            assert "DEMO_HELLO_V2" in out, f"Persistence across reboot failed: {out!r}"

            out = run_cmd(q2, "/bin/pkg verify", "M10C_B2_VER", timeout=20)
            assert "OK demo-app-2.0.0-1" in out, f"Verify after reboot failed: {out!r}"

            out = run_cmd(q2, "/bin/pkg remove -y libdemo 2>&1 || echo RDEP_REJECTED", "M10C_RDEP", timeout=20)
            assert "RDEP_REJECTED" in out, f"Removing libdemo should have been rejected: {out!r}"

            out = run_cmd(q2, "/bin/pkg remove -y demo-app", "M10C_RM1", timeout=30)
            assert "committed" in out, f"Remove demo-app failed: {out!r}"

            out = run_cmd(q2, "/bin/pkg remove -y libdemo", "M10C_RM2", timeout=30)
            assert "committed" in out, f"Remove libdemo failed: {out!r}"

            out = run_cmd(q2, "/bin/pkg history", "M10C_HIST", timeout=20)
            assert "install" in out and "upgrade" in out and "undo" in out and "remove" in out, f"History missing ops: {out!r}"
        except Exception:
            boot2_log = td_path / "boot2.log"
            if boot2_log.exists():
                lines = boot2_log.read_text(encoding="utf-8", errors="replace").splitlines()
                print("=== boot2.log (last 100 lines) ===", file=sys.stderr)
                print("\n".join(lines[-100:]), file=sys.stderr)
            raise
        finally:
            q2.kill()

    print("M10c package manager verification: PASS")


if __name__ == "__main__":
    main()
