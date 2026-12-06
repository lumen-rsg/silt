#!/usr/bin/env python3
"""Verify M10g hardware PL031 RTC integration across kernel, filesystem, sysinfo, and pkgd in SMP4 QEMU."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from test_m5c_service import RamQemuSession, SESSION_PROMPT, pick_free_port, run_cmd
from test_m10c_pkg import build_spkg, compile_demo_hello
from test_m10e_https import build_https_test_disk, gen_tls_certs, start_https_server


class RtcQemuSession(RamQemuSession):
    def __init__(self, neva_tools: Path, kernel: Path, disk_img: Path,
                 smp: int, fwd_port: int, log_path: Path,
                 extra_args: list[str] | None = None):
        sys.path.insert(0, str(neva_tools))
        from qemu_dtb import prepared_qemu_command
        cmd = [
            "qemu-system-aarch64", "-M", "virt,gic-version=3",
            "-cpu", "cortex-a72", "-smp", str(smp), "-m", "256M",
            "-nographic", "-kernel", str(kernel),
            "-drive", f"file={disk_img},format=raw,if=none,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-device", "virtio-rng-device",
            "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{fwd_port}-:22",
            "-device", "virtio-net-device,netdev=net0",
        ]
        if extra_args:
            cmd.extend(extra_args)
        self._prepared_ctx = prepared_qemu_command(cmd, kernel)
        self._log_path = log_path
        self._log = None
        self._proc = None
        self.output = bytearray()


def parse_epoch(out: str) -> int:
    matches = re.findall(r"\b(\d{10,})\b", out)
    if not matches:
        raise AssertionError(f"no unix epoch found in output:\n{out}")
    return int(matches[-1])


def dump_tail(log_path: Path) -> None:
    if log_path.exists():
        lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
        print(f"=== {log_path.name} (last 80 lines) ===", file=sys.stderr)
        print("\n".join(lines[-80:]), file=sys.stderr)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--neva-build", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external"))
    ap.add_argument("--smp", type=int, default=4)
    args = ap.parse_args()

    kernel = args.neva_build / "neva.elf"
    neva_tools = args.neva_source / "tools"
    key_path = args.silt_source / "tests/pkg/dev-signing-key.pem"
    mkpkg = args.silt_source / "tools/mkpkg.py"
    if not kernel.exists():
        print(f"missing kernel: {kernel}", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        cert_dir = td_path / "certs"
        cert_dir.mkdir()
        ca_crt, srv_crt, srv_key, _, _ = gen_tls_certs(cert_dir)

        srv_root = td_path / "srv"
        v1_dir = srv_root / "v1"
        v1_dir.mkdir(parents=True)

        app_root = td_path / "app_root"
        (app_root / "bin").mkdir(parents=True)
        compile_demo_hello(args.silt_source, args.silt_build, args.neva_source, "DEMO_HELLO_RTC_V1", app_root / "bin/demo-hello")
        (app_root / "bin/demo-hello").chmod(0o755)
        build_spkg(
            args.silt_source, key_path,
            {"name": "demo-app", "version": "1.0.0", "release": 1, "summary": "RTC demo app", "license": "MIT",
             "provides": ["demo-app"], "requires": []},
            app_root, v1_dir / "demo-app-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(v1_dir), "--key", str(key_path)], check=True)

        disk_img = td_path / "silt-m10g.img"
        build_https_test_disk(args.silt_source, args.neva_source, args.silt_build, ca_crt, disk_img)

        httpd, https_port = start_https_server(srv_root, srv_crt, srv_key)
        try:
            # Boot 1: default QEMU RTC synced to host UTC clock
            boot1_log = td_path / "m10g_rtc_boot1.log"
            host_now = int(time.time())
            today_utc = datetime.now(timezone.utc).strftime("%Y-%m-%d")

            q = RtcQemuSession(neva_tools, kernel, disk_img, args.smp, pick_free_port(), boot1_log)
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot 1 did not reach shell prompt")

                out = run_cmd(q, "/bin/sysinfo", "M10G_SYSINFO", timeout=15)
                assert re.search(r"RTC:\s+pl031\s+\(\d{10,}\s+s\)", out), f"sysinfo missing RTC:\n{out}"

                out1 = run_cmd(q, "date +%s", "M10G_DATE1", timeout=15)
                guest_now = parse_epoch(out1)
                drift = abs(guest_now - host_now)
                assert drift <= 120, f"guest epoch {guest_now} drifted {drift}s from host {host_now}"

                run_cmd(q, "sleep 2", "M10G_SLEEP1", timeout=15)
                out2 = run_cmd(q, "date +%s", "M10G_DATE2", timeout=15)
                guest_after = parse_epoch(out2)
                assert guest_after >= guest_now + 1, f"clock did not advance: {guest_now} -> {guest_after}"

                # Filesystem timestamps: NevFS + private /tmp + utimensat (touch)
                run_cmd(q, "echo rtc > /var/lib/shell/rtc_test.txt", "M10G_FS_WR", timeout=15)
                out_stat = run_cmd(q, "stat -c %Y /var/lib/shell/rtc_test.txt", "M10G_STAT1", timeout=15)
                mt1 = parse_epoch(out_stat)
                assert abs(mt1 - host_now) <= 120, f"NevFS file mtime {mt1} drifted from host {host_now}"

                run_cmd(q, "sleep 2 && touch /var/lib/shell/rtc_test.txt", "M10G_TOUCH", timeout=15)
                out_stat2 = run_cmd(q, "stat -c %Y /var/lib/shell/rtc_test.txt", "M10G_STAT2", timeout=15)
                mt2 = parse_epoch(out_stat2)
                assert mt2 >= mt1 + 1, f"utimensat/touch did not advance mtime: {mt1} -> {mt2}"

                run_cmd(q, "echo tmp > /tmp/rtc_tmp.txt", "M10G_TMP_WR", timeout=15)
                out_tmp = run_cmd(q, "stat -c %Y /tmp/rtc_tmp.txt", "M10G_TMP_STAT", timeout=15)
                mt_tmp = parse_epoch(out_tmp)
                assert abs(mt_tmp - host_now) <= 120, f"/tmp file mtime {mt_tmp} drifted from host {host_now}"

                # Package manager RTC integration
                out = run_cmd(q, f"/bin/pkg repo add main https://10.0.2.2:{https_port}/v1", "M10G_REPO_ADD", timeout=20)
                assert "saved" in out, out
                out = run_cmd(q, "/bin/pkg update", "M10G_UPD", timeout=30)
                assert "Updated 'main': 1 package(s)." in out, out
                out = run_cmd(q, "/bin/pkg repo list", "M10G_REPO_LIST", timeout=15)
                assert f"last sync: {today_utc}" in out, f"repo list missing sync timestamp:\n{out}"

                out = run_cmd(q, "/bin/pkg install -y demo-app", "M10G_INST", timeout=45)
                assert "committed (1 package(s))" in out, out

                out = run_cmd(q, "/bin/pkg info demo-app", "M10G_INFO", timeout=15)
                assert f"Installed   : {today_utc}" in out and "UTC" in out, f"pkg info missing Installed timestamp:\n{out}"

                out = run_cmd(q, "/bin/pkg history", "M10G_HIST", timeout=15)
                assert today_utc in out and "UTC" in out, f"pkg history missing UTC timestamp:\n{out}"

                out = run_cmd(q, "/bin/pkg history info 1", "M10G_HIST_INFO", timeout=15)
                assert f"Timestamp   : {today_utc}" in out and "UTC" in out, f"pkg history info missing Timestamp:\n{out}"

                out_bin_stat = run_cmd(q, "stat -c %Y /bin/demo-hello", "M10G_BIN_STAT", timeout=15)
                mt_bin = parse_epoch(out_bin_stat)
                assert abs(mt_bin - host_now) <= 120, f"installed binary mtime {mt_bin} drifted from host {host_now}"

                print(f"[m10g] Boot 1 passed (guest={guest_now}, host={host_now}, fs_mtime={mt1}->{mt2}, bin_mtime={mt_bin})")
            except Exception:
                dump_tail(boot1_log)
                raise
            finally:
                q.kill()

            boot1_text = boot1_log.read_text(encoding="utf-8", errors="replace")
            assert "pl031 rtc initialized." in boot1_text, "pl031 rtc initialized. not found in boot1 log"

            # Boot 2: -rtc base=2030-01-15T12:00:00 (after 30-day cert expiry)
            boot2_log = td_path / "m10g_rtc_boot2.log"
            target_iso = "2030-01-15T12:00:00"
            target_epoch = int(datetime(2030, 1, 15, 12, 0, 0, tzinfo=timezone.utc).timestamp())
            q2 = RtcQemuSession(
                neva_tools, kernel, disk_img, args.smp, pick_free_port(), boot2_log,
                extra_args=["-rtc", f"base={target_iso}"],
            )
            q2.start()
            try:
                if not q2.read_until(SESSION_PROMPT, timeout=90):
                    raise TimeoutError("boot 2 did not reach shell prompt")

                out = run_cmd(q2, "date +%s", "M10G_DATE_2030", timeout=15)
                guest_2030 = parse_epoch(out)
                assert target_epoch <= guest_2030 <= target_epoch + 60, (
                    f"custom 2030 RTC mismatch: expected ~{target_epoch}, got {guest_2030}"
                )

                out = run_cmd(q2, "/bin/pkg update 2>&1 || echo TLS_EXPIRED_REJECTED", "M10G_UPD_EXP", timeout=30)
                assert "TLS_EXPIRED_REJECTED" in out, out
                assert "certificate has expired" in out, f"expected expired cert error, got:\n{out}"
                assert "system clock: 2030-01-15" in out, f"expected 2030-01-15 system clock in error, got:\n{out}"

                print(f"[m10g] Boot 2 2030-RTC + TLS expiry check passed (guest={guest_2030})")
            except Exception:
                dump_tail(boot2_log)
                raise
            finally:
                q2.kill()
        finally:
            httpd.shutdown()

    print("M10g PL031 RTC full system + pkgd verification PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
